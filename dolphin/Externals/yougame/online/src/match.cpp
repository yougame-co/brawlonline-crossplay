// YouGame native match flow and queue rules.
#include "match.hpp"
#include "agent_test.hpp"
#include "omc_release.hpp"
#include "omc_codes.hpp"
#include "omc_sign.hpp"
#include "program_hash.hpp"
#include "monocypher-ed25519.h"
#include "omc/room_relay.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>
#include <vector>

namespace ygonline {
namespace {
using V = json::Value;
std::string str(const V& v, const char* k) { return v.str(k).value_or(""); }
V parse(const std::string& s) { auto v = json::parseLoose(s); return v ? std::move(*v) : V{}; }
void wipe(std::string& s) { crypto_wipe(s.data(),s.size()); s.clear(); }
std::string unhex(const std::string& s) {
  if (s.size()%2 || s.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return {};
  std::string out; out.reserve(s.size()/2);
  for (size_t i=0;i<s.size();i+=2) {
    const auto d=[](char c){ return c<='9'? c-'0' : (c|32)-'a'+10; };
    out += char(d(s[i])*16+d(s[i+1]));
  }
  return out;
}
// For join codes and the replay journal.
std::string sha256(const std::string& m, const ReplayExpired& expired = {}) {
  Sha256 hash;
  size_t at=0;
  do {
    if (expired && expired()) return {};
    const auto n=std::min<size_t>(65536,m.size()-at);
    hash.add(m.data()+at,n); at+=n;
  } while (at<m.size());
  return hash.finish();
}
bool proposal(const std::string& p) { return p.size()==32 && p.find_first_not_of("0123456789abcdef")==std::string::npos; }
std::string statusCode(const std::string& code) {
  if (code=="noAnswer") return "unreachable"; // local request timeout
  if (code.empty() || code.size()>40 || code.find_first_not_of(
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")!=std::string::npos) return "other";
  return code;
}
const char* const CUP_GONE="The match room is gone. Enter your code again or check your bracket.";
const char* const SET_GONE="The match room is gone. This set may not count.";
const char* cupError(const std::string& code) {
  if (code=="cup_unknown") return "That match code isn't right. Check it and try again.";
  if (code=="cup_early") return "This match isn't open yet.";
  if (code=="cup_over") return "This match is over.";
  if (code=="cup_taken") return "Someone else is using this code. Ask the organizer for a new one.";
  if (code=="cup_account") return "Sign in with the account you entered the tournament with.";
  if (code=="cup_same_key") return "Both players are using the same copy of the game's player data. Each needs their own.";
  if (code=="cup_replaced") return "Your code was replaced. Enter the new one.";
  if (code=="cup_wait") return "Too many tries. Try again in a minute.";
  if (code=="build_mismatch") return "Your game files are different. Both players need the same version.";
  if (code=="update_required") return "Update your game to play tournament matches.";
  return nullptr;
}
// False when an account's direct search isn't something this app or site can do. The site names an unknown player
// only when it looks the code up as an account's, which would never find a guest.
bool directTaken(const V& a,bool automatic) {
  const auto code=str(a,"code");
  // Automatic selection already exposes these refusals to games. A game
  // probing account-only Direct instead expects the unsupported signal.
  if (automatic && (code=="search_unavailable" || code=="ambiguous_direct")) return true;
  for (const char* no:{"unsupported","search_unavailable","bad_request","badRequest","unknown_code","ambiguous_direct"})
    if (code==no) return false;
  return str(a,"error").rfind("Unknown request",0)!=0;
}
std::string words(const V& a) {
  const auto code = str(a,"code");
  if (code=="search_replaced" || code=="replaced") return "You're searching from another window.";
  if (code=="unreachable") return "Couldn't reach YouGame. Check your connection.";
  const auto error = str(a,"error");
  // A request this app or page doesn't know yet (a newer library on an older app) is never shown as is: the box read
  // "YouGame: Unknown request". Match::refusal logs which request it was.
  if (error.rfind("Unknown request",0)==0) return "This YouGame version can't do that yet. Update YouGame and try again.";
  return error.empty()? "Couldn't go online. Try again." : error;
}
std::string clean(std::string s) { // NAME=value lines cannot carry embedded line breaks or NULs.
  for (auto& c:s) if (c=='\n' || c=='\r' || c=='\0') c=' ';
  return s;
}
// A go frame's (or ticket result's) `equiv: {group, tags}` as OMC_EQUIV's comma list, or "" unless
// it is exactly what libomc accepts: 2..24 lower-case 64-hex tags, strictly ascending, group the first,
// our own fingerprint among them.
// libomc refuses the whole ticket on a bad OMC_ line, so anything else sends nothing.
std::string lower(std::string s) { for (auto& c:s) if (c>='A'&&c<='F') c=char(c-'A'+'a'); return s; }
bool reservedOptions(const V& t) {
  return t.get("opponent_game") || t.get("cup") || t.get("direct") || t.get("connect_code") || t.get("create_room") || t.get("room_code") || t.get("pair");
}
std::string roomLower(std::string s) { for (auto& c:s) if (c>='A'&&c<='Z') c=char(c-'A'+'a'); return s; } // lower is for hex
std::string equivTags(const json::Value* e,const std::string& mine) {
  if (!e || e->type!=json::Value::Type::Object || mine.size()!=64) return "";
  const auto* tags=e->get("tags");
  if (!tags || tags->type!=json::Value::Type::Array || tags->array.size()<2 || tags->array.size()>24) return "";
  std::string out, last;
  for (const auto& t:tags->array) {
    if (t.type!=json::Value::Type::String || t.string.size()!=64) return "";
    for (const char c:t.string) if (!((c>='0'&&c<='9')||(c>='a'&&c<='f'))) return "";
    if (!last.empty() && t.string<=last) return "";
    if (!out.empty()) out+=',';
    out+=t.string; last=t.string;
  }
  if (e->str("group")!=tags->array.front().string) return ""; // present, and the smallest tag
  return out.find(mine)==std::string::npos?"":out;          // our own build is one of them
}
std::string capped(std::string s,size_t n) { // the site's words, kept to whole UTF-8 characters
  if (s.size()<=n) return s;
  while (n && (static_cast<unsigned char>(s[n])&0xC0)==0x80) --n;
  s.resize(n); return s;
}
// Display text for the players in the match. Strip C0, DEL and UTF-8 C1 controls before trimming and capping.
std::string guestName(const std::string& raw) {
  std::string name;
  for (size_t i=0;i<raw.size();++i) {
    const auto c=static_cast<unsigned char>(raw[i]);
    if (c<32 || c==127) continue;
    if (c==0xc2 && i+1<raw.size() && static_cast<unsigned char>(raw[i+1])>=0x80 &&
        static_cast<unsigned char>(raw[i+1])<=0x9f) { ++i; continue; }
    if (c!=' ' || !name.empty()) name+=raw[i];
  }
  name=capped(name,256);
  while (!name.empty() && name.back()==' ') name.pop_back();
  return name;
}
// A sentence from the site for the player: one line of plain text, or nothing.
std::string sentence(std::string text) {
  for (auto& c:text) if (c=='\n' || c=='\r' || c=='\t') c=' ';
  if (text.find_first_of("<>")!=std::string::npos) return {};
  text=capped(guestName(text),200);
  while (!text.empty() && text.back()==' ') text.pop_back();
  return text;
}
// The name on a guest's queue request: at most 32 characters as the site counts them (UTF-16), whole ones only.
std::string queueName(const std::string& raw) {
  const auto name=guestName(raw);
  size_t units=0,end=0;
  while (end<name.size()) {
    const auto c=static_cast<unsigned char>(name[end]);
    const size_t bytes=c<0x80?1:c<0xe0?2:c<0xf0?3:4;
    units+=bytes==4?2:1;
    if (units>32 || end+bytes>name.size()) break;
    end+=bytes;
  }
  auto out=name.substr(0,end);
  while (!out.empty() && out.back()==' ') out.pop_back();
  return out;
}
}
std::string matchHex(const std::string& bytes) {
  const char* h="0123456789abcdef";
  std::string out; out.reserve(bytes.size()*2);
  for (unsigned char c:bytes) { out+=h[c>>4]; out+=h[c&15]; }
  return out;
}
std::string sha256Hex(const std::string& bytes, const ReplayExpired& expired) { return matchHex(sha256(bytes, expired)); }
// An omc join code (omc src/udp.c): base32 of secret[10], ip[4] port[2] per address, then
// sha256(all before)[0]. Older copies in the same pools send and read these, so the room's
// "code" is one too; the address is 0.0.0.0:0 because the match link carries the packets.
static const char CODE_DIGITS[]="0123456789ABCDEFGHJKMNPQRSTVWXYZ";
std::string matchJoinCode(const std::string& secret) {
  if (secret.size()!=10) return {};
  std::string b; b.reserve(17); b+=secret; b.append(6,'\0'); auto h=sha256(b); b+=h[0]; wipe(h);
  std::string out; uint32_t acc=0; int have=0;
  for (unsigned char c:b) { acc=acc<<8|c; have+=8; while (have>=5) { have-=5; out+=CODE_DIGITS[acc>>have&31]; } }
  if (have) out+=CODE_DIGITS[acc<<(5-have)&31];
  wipe(b); acc=0;
  return out;
}
std::string matchCodeSecret(const std::string& code) {
  std::string b; b.reserve(10+4*6+1); uint32_t acc=0; int have=0;
  for (char c:code) {
    if (c>='a' && c<='z') c=char(c-32);
    if (c==' ' || c=='-' || c=='\n' || c=='\r') continue;
    if (c=='O') c='0';
    if (c=='I' || c=='L') c='1';
    const char* at=c?std::strchr(CODE_DIGITS,c):nullptr;
    if (!at) { wipe(b); return {}; }
    acc=acc<<5|uint32_t(at-CODE_DIGITS); have+=5;
    if (have>=8) { if (b.size()==10+4*6+1) { wipe(b); return {}; } have-=8; b+=char(acc>>have); }
  }
  acc=0;
  if (b.size()<10+7 || (b.size()-11)%6) { wipe(b); return {}; }
  auto body=b.substr(0,b.size()-1); auto h=sha256(body); wipe(body);
  const bool ok=h[0]==b.back(); wipe(h);
  std::string secret=ok?b.substr(0,10):std::string(); wipe(b);
  return secret;
}
namespace {
namespace fs = std::filesystem;
// The Ed25519 public key (lower-case hex) of a 32-byte session seed; the secret half is wiped here.
std::string publicKey(const std::string& seed32) {
  uint8_t seed[32], secret[64], pub[32];
  std::memcpy(seed,seed32.data(),32); crypto_ed25519_key_pair(secret,pub,seed);
  crypto_wipe(seed,sizeof seed); crypto_wipe(secret,sizeof secret);
  return matchHex(std::string(reinterpret_cast<char*>(pub),32));
}
// UTF-8 paths on every OS; u8path is deprecated from C++20 on.
fs::path utf8Path(const std::string& s) {
#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)
  return fs::path(std::u8string(s.begin(),s.end()));
#else
  return fs::u8path(s);
#endif
}
std::string utf8(const fs::path& p) {
  const auto u=p.u8string(); return std::string(u.begin(),u.end());
}
} // namespace
std::vector<std::string> Platform::listFiles(const std::string& dir,const std::string& suffix) {
  std::vector<std::string> out; std::error_code e;
  for (fs::directory_iterator it(utf8Path(dir),e),end; !e && it!=end; it.increment(e)) {
    const auto name=utf8(it->path().filename());
    if (name.size()>suffix.size() && name.compare(name.size()-suffix.size(),suffix.size(),suffix)==0 && it->is_regular_file(e))
      out.push_back(utf8(it->path()));
  }
  std::sort(out.begin(),out.end());
  return out;
}
std::string Platform::readFile(const std::string& path,size_t max) {
  std::error_code e; const auto n=fs::file_size(utf8Path(path),e);
  if (e || n==0 || n>max) return {};
  std::ifstream f(utf8Path(path),std::ios::binary); if (!f) return {};
  std::string out(size_t(n),'\0');
  if (!f.read(out.data(),std::streamsize(n)) || f.peek()!=std::char_traits<char>::eof()) return {};
  return out;
}
bool Platform::removeFile(const std::string& path) { std::error_code e; return fs::remove(utf8Path(path),e); }
MatchConfig MatchConfig::read(const std::string& bytes, MatchConfig c) {
  const auto v=parse(bytes);
  const auto field=[&](const char* k,std::string& out){ if (auto s=v.str(k)) out=*s; };
  field("slug",c.slug); field("version",c.version); field("pool",c.pool); field("omc_pool",c.pool);
  field("omc_fingerprint",c.fingerprint); field("profile",c.profile); field("omc_profile",c.profile);
  for (const char* key:{"engine_release","omc_engine_release"})
    if (v.get(key)) c.engineRelease=str(v,key);
  field("omc_data_dir",c.dataDir); field("copy_build",c.copyBuild);
  if (auto b=v.flag("staging")) c.staging=*b;
  if (auto b=v.flag("guest")) c.guest=*b;
  // Zero marks a present but invalid count. Only an absent field takes its default.
  const auto count=[](const V& obj,const char* key,int fallback) {
    return obj.get(key)?int(obj.integer(key,1,8).value_or(0)):fallback;
  };
  c.seats=count(v,"seats",c.seats);
  if (const auto* m=v.get("modes"); m && c.modes.empty()) {
    for (const auto& e:m->array) {
      const int players=count(e,"players",0);
      c.modes.push_back({str(e,"id"),str(e,"pool"),players,count(e,"minPlayers",players),
                         count(e,"seatsPerComputer",-1)});
    }
  }
  const auto requested=v.str("mode");
  const auto id=requested.value_or("unranked");
  if (c.modes.empty()) {
    constexpr int legacyPlayers=2;
    c.selected={id,"",legacyPlayers,legacyPlayers,c.seats};
  } else {
    auto it=std::find_if(c.modes.begin(),c.modes.end(),[&](const Mode& m){return m.id==id;});
    if (it==c.modes.end() && !requested) it=c.modes.begin();
    if (it==c.modes.end() || it->id.empty()) c.selected={id,"",0,0,0};
    else c.selected=*it;
    if (c.selected.seatsPerComputer==-1) c.selected.seatsPerComputer=c.seats;
  }
  auto& mode=c.selected;
  if (v.str("pool") || v.str("omc_pool") || mode.pool.empty()) mode.pool=c.pool;
  const int total=count(v,"players",mode.players);
  mode.players=total<=mode.players?total:0;
  return c;
}
const char* MatchConfig::validationError() const {
  if (engineRelease && !validEngineRelease(*engineRelease)) return BAD_ENGINE_RELEASE;
  const auto& m=selected;
  // These pool names already encode the wire major. A missing v4 handoff
  // must never put an omc-1 listing on the legacy ticket path.
  if (namedMesh() && (!omc1() || m.pool.size()==6))
    return "This pool needs a game with group play enabled.";
  if (m.pool.rfind("omc-0:",0)==0 && m.players>2)
    return "Choose a group pool for more than two players.";
  if (m.players<2 || m.players>8 || m.minPlayers<1 || m.minPlayers>m.players ||
      seats<1 || seats>m.seatsPerComputer || m.seatsPerComputer>m.players)
    return "Couldn't read the match options.";
  return nullptr;
}
std::string MatchConfig::roomTarget(const V& invite) const {
  // Invitations handed over by the app stay on its account path, even with a guest manifest.
  Object target; target.str("room",str(invite,"room")).flag("guest",false);
  // The app's join push names the invited mode. Never import arbitrary Find options from a push.
  if (!modes.empty()) if (auto id=invite.str("inviteMode")) target.str("mode",*id);
  return target.text();
}
namespace {
// The room relay's omc_link as a MatchChannel: the match's packets over the room's socket. done() when the last
// holder (the driver's give(), or Match) lets go.
class RelayChannel final : public MatchChannel {
public:
  explicit RelayChannel(const omc_link& l) : link_(l) {}
  ~RelayChannel() override { if (link_.done) link_.done(link_.ctx); }
  State state(uint16_t) const override { return Up; }
  void send(uint16_t, const void* p, size_t n) override { link_.send(link_.ctx, static_cast<const uint8_t*>(p), n); }
  size_t read(uint16_t, uint8_t* p, uint32_t us) override { return link_.read(link_.ctx, p, us); }
private:
  omc_link link_;
};
}
struct Match::Link {
  std::shared_ptr<MatchChannel> channel;
  uint16_t id = 0;
  bool local = false;
  bool silent = false; // OMC_TEST_DROP_PEER=2: drain incoming packets, preserving read timeouts
  bool relay = false; // over the room (no app link to close)
  std::atomic<bool> finished{false};
  bool completionQueued = false, drained = false; // on the loop: receipts posted before done() ran
  MatchLinkCalls give() {
    // The driver owns this reference independently of Match/Session until done exactly once.
    auto* held=new std::shared_ptr<Link>(self.lock());
    MatchLinkCalls c;
    c.ctx=held;
    c.send=[](void* ctx,const void* p,size_t n){
      auto& l=**static_cast<std::shared_ptr<Link>*>(ctx);
      if (!l.silent) l.channel->send(l.id,p,n);
    };
    c.read=[](void* ctx,uint8_t* p,uint32_t us){
      auto& l=**static_cast<std::shared_ptr<Link>*>(ctx);
      const auto n=l.channel->read(l.id,p,us);
      return l.silent?size_t(0):n;
    };
    c.done=[](void* ctx){ auto* l=static_cast<std::shared_ptr<Link>*>(ctx); (*l)->finished=true; delete l; };
    return c;
  }
  std::weak_ptr<Link> self;
};
Match::Match(Loop& l, Platform& p, MatchConfig c, Send s, Channel open)
    :loop_(l),platform_(p),config_(std::move(c)),active_(config_),write_(std::move(s)),channelOpen_(std::move(open)) {
  // Every omc_rr_* call is on this loop; it calls back only from inside them. No wake: tick pumps every 10 ms.
  omc_room_host h{};
  h.ctx=this;
  h.send_frame=[](void* ctx,const char* f,size_t n){
    auto* m=static_cast<Match*>(ctx); if (!m->conn_) return -1;
    m->roomFrame(std::string(f,n)); return 0;
  };
  h.log=[](void* ctx,const char* line){ static_cast<Match*>(ctx)->platform_.log(line); };
  rr_=omc_rr_new(&h);
}
Match::~Match() { wipe(nextPairSeed_); wipe(submittedPairSeed_); omc_rr_free(rr_); wipe(request_); wipe(findSeed_); wipe(sessionSeed_); wipe(identity_); wipe(secret_); wipe(output_); }
int Match::pairId(char* out) {
  if (!out) return -1;
  out[0]=0;
  std::lock_guard lock(snapshot_);
  if (!requestPairId) return -1;
  const auto now=loop_.now();
  if (!pairRequest_) {
    auto pending=std::make_shared<PairRequest>();
    pending->until=now+8000;
    // No request at library startup. A late reply belongs only to its
    // original poll, even if the game has already started a new search.
    loop_.post([weak=std::weak_ptr<PairRequest>(pending),fetch=requestPairId]{
      if (weak.expired()) return;
      fetch([weak](std::string id) {
        if (auto p=weak.lock()) {
          p->id=std::move(id);
          p->done=true;
        }
      });
    });
    pairRequest_=std::move(pending);
    return 0;
  }
  if (now>=pairRequest_->until) { pairRequest_.reset(); return -1; }
  if (!pairRequest_->done) return 0;
  const auto reply=std::move(pairRequest_);
  if (!pairHex(reply->id,32)) return -1;
  std::memcpy(out,reply->id.c_str(),33);
  return 1;
}

int Match::pairKey(char* out) {
  if (!out) return 0;
  out[0]=0;
  std::lock_guard lock(snapshot_);
  if (nextPairSeed_.empty()) nextPairSeed_=platform_.random(32);
  if (nextPairSeed_.size()!=32) { wipe(nextPairSeed_); return 0; }
  const auto pub=publicKey(nextPairSeed_);
  std::memcpy(out,pub.c_str(),65);
  return 1;
}
uint64_t Match::resetSnapshot(bool newFind,bool paired) {
  std::lock_guard lock(snapshot_);
  pairRequest_.reset();
  wipe(submittedPairSeed_);
  if (newFind && paired) submittedPairSeed_.swap(nextPairSeed_);
  else wipe(nextPairSeed_);
  clearSnapshot(newFind);
  // Until Loop handles the post, expose neither the old search's wait nor a ready match.
  // A failure already delivered before Cancel stays readable until the next Find.
  if (!failed_ && (shownPhase_!="idle" || !text_.empty())) {
    shownPhase_="idle"; text_.clear();
    status_=Object().str("phase",shownPhase_).str("text",text_).flag("queued",false).text();
    ++shown_;
  }
  lobbyStatus_.clear(); roomError_.clear(); pairStatus_.clear();
  heldInvite_.clear(); roomLeft_.clear();
  if (newFind) setResult_.clear();
  return ++requestedFind_;
}
// An incoming invitation cannot replace a running match. Keep only safe
// options for a later explicit room Find. A pending Find or Cancel has
// already retired this match, so a newer join still takes its own turn.
bool Match::holdInvite(const V& invite) {
  if (phase_!="matched" || (!mesh_ && !hosted_ && (!current_ || current_->finished))) return false;
  std::lock_guard lock(snapshot_);
  if (runningFind_!=requestedFind_) return false;
  joinedHello_=true;
  const auto room=roomLower(str(invite,"room")), mode=str(invite,"inviteMode");
  if (!Rooms::validCode(room) || room==roomLower(friendRoom_) || room==roomLower(room_)) return true;
  Object kept; kept.str("room",room);
  for (const auto& m:config_.modes) if (m.id==mode) { kept.str("inviteMode",mode); break; }
  heldInvite_=config_.roomTarget(parse(kept.text()));
  return true;
}
// A repeated Find of the room this game is in changes nothing, so it must not reset the running match's
// snapshot either. A Find or Cancel already on its way (requestedFind_) or a released link means it isn't in it.
bool Match::sameRoom(const std::string& mode,const std::string& target) const {
  if (mode!="room") return false;
  const auto options=parse(target);
  if (reservedOptions(options)) return false;
  const auto code=roomLower(str(options,"room"));
  std::lock_guard lock(snapshot_);
  return !code.empty() && (code==openRoom_ || code==openAlias_) && runningFind_==requestedFind_ && !failed_ &&
         !(shownPhase_=="matched" && (!current_ || current_->finished));
}
void Match::clearSnapshot(bool newFind) {
  roomOpen_=false;
  comparisonId_=0;
  otherVersion_=0;
  readyMesh_.reset(); wipe(output_); handed_=true; taken_=false; opponent_.clear();
  poolFind_.reset();
  // The caller can read status immediately after posting a replacement or Cancel.
  if (queued_ || (newFind && failed_)) {
    if (failed_) { failed_=false; shownPhase_="idle"; text_.clear(); }
    queued_=false;
    status_=Object().str("phase",shownPhase_).str("text",text_).flag("queued",false).text();
    ++shown_;
  }
}
void Match::show(const std::string& phase,const std::string& text,const std::string& error,const std::string& code,bool opened,const std::string& roomMode,const std::string& reason) {
  const std::string shown=phase=="queue" && !accepted_.empty()?"proposed":phase;
  std::lock_guard lock(snapshot_);
  // The caller can reset during a callback, before Loop advances generation_.
  if (runningFind_!=requestedFind_) { phase_=phase; return; }
  auto o=Object().str("phase",shown).str("text",text); // text may refer to text_
  queued_=phase=="queue" && mode_=="queue" && conn_ && (opened || queued_);
  if (!queued_ || shown!="queue") otherVersion_=0;
  o.flag("queued",queued_);
  if ((guestRoom() || ((automatic_ || accountCode()) && !finding_)) && phase!="idle") o.str("identity",guest()?"guest":withoutApp_?"library":"app");
  // The account the site gave this seat to, in its own words. A go's fresh ticket is the same seat's, so it stays.
  if (const auto account=str(ticket_,"account"); !account.empty() && phase!="idle") o.str("account",account);
  if (!error.empty()) o.str("error",error).str("code",statusCode(code));
  if (!roomMode.empty()) o.str("room_mode",roomMode);
  if (!reason.empty()) o.str("reason",reason);
  if (!error.empty() && retryAfter_>0) o.num("retry_after",retryAfter_);
  if (preparingAt_) o.flag("preparing",true);  // a friend in the room is still getting the build
  // Same status as what next() last had to report: not a new event.
  if (o.text()==status_ && phase==phase_ && text==text_ && failed_==!error.empty()) return;
  phase_=phase; shownPhase_=shown; status_=o.text(); failed_=!error.empty(); text_=text; ++shown_;
}
int64_t Match::ask(const std::string& type,const std::string& body,std::function<void(const V&)> done,int64_t timeout,Broker route) {
  const auto id=++next_;
  const auto value=parse(body);
  Object o; o.num("id",id).str("type",type);
  for (const auto& [k,v]:value.object) if (k!="id" && k!="type") o.raw(k,dump(v));
  const bool receipt=type=="matchReceipt";
  const bool own=route==Broker::Current ? localBroker() || receipt : route==Broker::Local;
  // File uploads and detached room opens outlive a change of Find.
  const bool always=receipt || (route!=Broker::Current && type=="netOpen");
  pending_.emplace(id,Pending{type,loop_.now()+timeout,generation_,std::move(done),always,own});
  if (!(own && localSend?localSend:write_)("yg "+o.text()+"\n")) {
    // Same delivery discipline as real replies; never recursively fail a half-built request.
    pending_[id].until=loop_.now();
  }
  return id;
}
namespace {
constexpr const char* NO_SLUG="This game hasn't set its YouGame slug.";
constexpr const char* ONLINE_UNAVAILABLE="Online play through YouGame isn't available for this copy right now.";
}
void Match::find(const std::string& mode,const std::string& target) {
  find(mode,target,MatchConfig::read(target,config_));
}
// Use the same resolved settings as the host, including the launching app's staging choice.
void Match::find(const std::string& mode,const std::string& target,MatchConfig active,uint64_t request) {
  // An invitation on Loop belongs to the running search. Never adopt a pending Find's id.
  const auto owner=request?request:runningFind_;
  { std::lock_guard lock(snapshot_); if (owner!=requestedFind_) return; }
  // A new Find can beat the next pump after set_report + done.
  if (flushSet()) detachSet();
  const auto t=parse(target);
  const auto selectedRoom=str(t,"room");
  // The driver can release its link and Find again before the next pump. That match is over: end it
  // first, or a rematch by the same code looks like the room this copy is still in. The caller's
  // resetSnapshot has already cleared taken_, so finishLink can't tell.
  const bool released=phase_=="matched" && !mesh_ && !hosted_ && (!current_ || current_->finished);
  if (released) over();
  else if (!request && mode=="room" && !reservedOptions(t) && !selectedRoom.empty() && roomLower(selectedRoom)==roomLower(friendRoom_)) return;
  // The host can be out for a moment after a match, on the way back to the same code.
  const bool rematch=mode=="room" && !lastRoom_.empty() && roomLower(selectedRoom)==lastRoom_ && loop_.now()-lastRoomAt_<60000;
  lastRoom_.clear();
  cancel(); // retire the old room and its callbacks before publishing under the new id
  {
    std::lock_guard lock(snapshot_);
    if (owner!=requestedFind_) return;
    clearSnapshot(true);
    heldInvite_.clear(); roomLeft_.clear();
    setResult_.clear();
    runningFind_=owner;
  }
  const auto badOptions=[this](const char* text){ fail(text,nullptr,"bad_options"); };
  const bool direct=mode=="direct", create=mode=="create_room";
  if (mode!="queue" && mode!="friend" && mode!="room" && mode!="invite" && !direct && !create) {
    // A game's own mistake, not a player's: say which call, so it shows in the game's first test.
    platform_.log("YouGame: find(\""+mode.substr(0,32)+"\") is not a match mode; use queue, friend, room or invite.");
    return badOptions("Choose queue, friend, room or invite.");
  }
  if (!target.empty()) { auto v=json::parse(target); if (!v || v->type!=V::Type::Object) return badOptions("Couldn't read the match options."); }
  if (const char* error=active.validationError()) return badOptions(error);
  // Older versions reject both new modes before touching the network.
  // Keep ignoring unrelated options from already shipped games.
  if (t.get("opponent_game") && ((!direct && mode!="friend") || !opponentGameId(str(t,"opponent_game"))))
    return badOptions("Choose a game for the opponent's code.");
  const auto* pair=t.get("pair");
  if ((mode=="queue" && (t.get("direct") || t.get("connect_code") || t.get("create_room") || t.get("room_code"))) ||
      ((direct || create || mode=="room") && (t.get("pair") || t.get("create_room") ||
       (mode!="room" && t.get("room")) || (!create && t.get("room_code")) ||
       (!direct && (t.get("direct") || t.get("connect_code"))))))
    return badOptions("Choose just one way to find a match.");
  // Public cross-play pools have no channel. Preserve named channels for
  // games using the separate joint-pool protocol.
  const auto& choice=active.selected;
  std::string cup;
  if (t.get("cup") || choice.id=="cup" || choice.pool=="omc-0:pplus-cup") {
    if (mode!="queue" || choice.id!="cup" || choice.pool!="omc-0:pplus-cup" ||
        choice.players!=2 || choice.minPlayers!=2 || choice.seatsPerComputer!=1 || active.seats!=1 ||
        t.get("room") || t.get("channel") || t.flag("ranked")==true || t.flag("joint_pool")==true ||
        active.engineRelease || active.omc1() || unhex(active.fingerprint).size()!=32)
      return badOptions("Choose a two-player tournament match.");
    for (char c:upperCode(str(t,"cup"))) if (c!=' ' && c!='-') cup+=c;
    if (!cupCode(cup)) return fail(cupError("cup_unknown"),nullptr,"cup_unknown");
  }
  if (mode=="queue" && !str(t,"channel").empty() &&
      ((choice.id=="2v2" && choice.pool=="omc-1:pplus-2v2") ||
       (choice.id=="bo3" && choice.pool=="omc-0:pplus-bo3") ||
       (choice.id=="unranked" && choice.pool=="omc-0:pplus" && t.flag("joint_pool")!=true)))
    return fail("Update your game to play this mode.",nullptr,"update_required");
  if (pair && (mode!="queue" || str(t,"account")=="auto" || t.get("room") ||
      t.flag("joint_pool")==true || t.flag("ranked")==true || !active.omc1() || active.selected.id!="2v2" ||
      active.selected.pool!="omc-1:pplus-2v2" || active.selected.players!=4 || active.seats!=1 ||
      pair->object.size()!=2 || !pairHex(str(*pair,"id"),32) || !pairHex(str(*pair,"partner"),64)))
    return badOptions("Choose a valid partner for a 2v2 search.");
  const bool byCode=direct || create || (mode=="room" && selectedRoom.size()==4);
  const bool group=(create || mode=="room") && active.omc1() && active.selected.players==4 &&
                   active.selected.minPlayers==4 && active.selected.seatsPerComputer==1 && active.seats==1;
  roomLobby_=group && t.flag("room_lobby")==true &&
             (active.freeForAll() || (active.selected.id=="2v2" && active.selected.pool=="omc-1:pplus-2v2"));
  const bool automatic=str(t,"account")=="auto";
  const bool teamCode=roomLobby_ && !active.freeForAll() && !automatic && !active.guest;
  const bool room=(!automatic && active.guest) || (!active.omc1() && choice.players==2) || teamCode;
  if (byCode && ((!direct && !room) || t.flag("ranked")==true))
    return badOptions("Choose guest play for a match by code.");
  if (byCode && teamCode && (t.get("channel") || unhex(active.fingerprint).size()!=32 ||
      (create && !t.get("room_code"))))
    return badOptions("Choose a private team room with a four-letter code.");
  if (active.selected.pool=="omc-1:pplus-ffa" && (!active.freeForAll() || !roomLobby_))
    return badOptions("Choose a four-player room for free-for-all.");
  if (roomLobby_) active.engineRelease.reset();
  if (direct && active.selected.players!=2) return badOptions("Direct matches need two players.");
  mode_=direct || create?"room":mode; target_=target; active_=std::move(active);
  if (mode_!="queue" && mode_!="room") active_.guest=false;
#ifdef YOUGAME_DEV_SITE
  if (t.flag("staging")==false) return badOptions("This test copy doesn't play on yougame.co.");
  if (!active_.guest) return badOptions("This test copy plays without a YouGame account.");
#endif
  // An empty slug isn't a failure yet: inside the app the hello answer names the game (the app knows which listing it
  // started), so a build the app runs needs no slug of its own. hello() fails with this message when nothing names it.
  if (active_.agentTest && !active_.staging) return badOptions("This test seat plays on staging only.");
  if (request && platform_.gameInFront()) focusUntil_=loop_.now()+10000;
  codeSeat_=rematch?lastCodeSeat_:std::nullopt;
  lastCodeSeat_.reset();
  automatic_=str(t,"account")=="auto";
  allowGuest_=active_.guest && t.flag("ranked")!=true && (!rankedSet() || cupSet());
  localAccount_=mismatchLogged_=false;
#ifdef YOUGAME_DEV_SITE
  automatic_=false; // a guest from the start
#endif
  if (automatic_) active_.guest=false; // probe the app first even if guest fallback is allowed
  auto name=str(t,"name");
  const auto first=name.find_first_not_of(" \t\r\n");
  name=first==std::string::npos?"":name.substr(first,name.find_last_not_of(" \t\r\n")-first+1);
  if (mode=="friend" && name.empty()) return badOptions("Enter your friend's YouGame name or player code.");
  if (mode=="room" && str(t,"room").empty()) return badOptions("Choose the room to join.");
  searchText_= mode=="friend"? "Waiting for "+name+"..." : mode=="invite"? "Pick a friend in YouGame..." : mode_=="room"? "Waiting for your friend..." : "Looking for an opponent...";
  const auto& selected=active_.selected;
  if (t.flag("joint_pool")==true && (active_.omc1() || !active_.staging || mode!="queue" || selected.players!=2 ||
      selected.seatsPerComputer!=1 || selected.pool.empty() || unhex(active_.fingerprint).size()!=32 ||
      t.flag("ranked")==true))
    return badOptions("Choose a shared two-player queue on staging for this pool.");
  Object lobby; lobby.num("version",1).num("minPlayers",selected.minPlayers).num("maxLocalPlayers",selected.seatsPerComputer);
  // A manifest that declares its pools per mode (modes[].pool) queues in that mode's pool with no extra line.
  if (active_.omc1() && !active_.namedMesh()) lobby.str("compatibility","OMC1:"+selected.pool);
  else if (!selected.pool.empty()) lobby.str("compatibility",selected.pool);
  Object req; req.num("players",selected.players).str("mode",selected.id).flag("ranked",t.flag("ranked").value_or(false)).raw("lobby",lobby.text());
  // The site looks this copy's replay-equivalence group up by its omc name tag when the build posted no playback
  // result of its own (another build's result naming this tag puts both in one group). Only a well-formed tag is sent.
  if (unhex(active_.fingerprint).size()==32) req.str("omc_fingerprint",lower(active_.fingerprint));
  if (active_.engineRelease) req.str("omc_engine_release",*active_.engineRelease);
  // The name and version the game's omc HELLO gives ("Your Game v1.2.3"), for the pool's build-pair record only.
  if (!active_.copyBuild.empty() && active_.copyBuild.size()<=256) req.str("copy_build",active_.copyBuild);
  // The game's own matchmaker, when it pairs its own copies itself: the pool
  // never pairs two seats with the same one. Only 1-32 of a-z 0-9 - goes on.
  if (const auto om=str(t,"own_mm"); ownName(om)) {
    req.str("own_mm",om);
    // Copies that name the same key can start a match together, so an ordinary search may pair them after all.
    if (const auto key=str(t,"own_mm_key"); mode=="queue" && t.flag("ranked")!=true && cup.empty() && !rankedSet() && !randomTeams() && ownName(key))
      req.str("own_mm_key",key);
  }
  if (!cup.empty()) req.str("cup",cup);
  if (accountSet()) {
    if (selected.players!=2 || selected.minPlayers!=2 || selected.seatsPerComputer!=1 || active_.seats!=1 ||
        active_.engineRelease || t.get("channel") || t.get("room") || t.flag("joint_pool")==true ||
        t.flag("ranked")==true || unhex(active_.fingerprint).size()!=32)
      return badOptions("Choose a two-player Ranked search.");
    req.str("queue","casual");
    if (!cupSet()) req.num("local_players",1);
  }
  if (randomTeams()) {
    if (!guest() && (t.flag("ranked")==true || t.get("room") || selected.players!=4 || selected.minPlayers!=4 ||
        selected.seatsPerComputer!=1 || active_.seats!=1 || unhex(active_.fingerprint).size()!=32))
      return badOptions("Choose a casual four-player team search.");
    req.num("omc_link",1);
  }
  if (pair) req.raw("omc_pair",dump(*pair));
  if (direct) {
    const auto other=upperCode(str(t,"direct")), own=upperCode(str(t,"connect_code"));
    // Only a guest names an own code. For an account the site looks it up.
    const bool ownNeeded=t.get("connect_code") || (active_.guest && !automatic_);
    if (!connectCode(other) || (ownNeeded && !connectCode(own)))
      return fail("That isn't a connect code (like ABCD#123)",nullptr,"bad_code");
    if (other==own) return fail("That's your own code. Enter your opponent's.",nullptr,"own_code");
    req.str("direct",other);
    if (!own.empty()) req.str("connect_code",own);
  }
  if (create) {
    { std::lock_guard lock(snapshot_); creatingRoom_=true; }
    req.flag("create_room",true);
    if (t.get("room_code") || active_.guest || automatic_) {
      const auto code=upperCode(str(t,"room_code"));
      if (!externalRoom(code)) return badOptions("Choose a valid four-letter room code.");
      req.str("room_code",code);
    }
  }
  if (mode=="friend") req.str("direct",name);
  directTo_=direct?upperCode(str(t,"direct")):mode=="friend"?name:"";
  // The answer to the site's "choose_opponent_game", when one code belongs to players of two games.
  if (t.get("opponent_game")) req.str("opponent_game",str(t,"opponent_game"));
  if (mode=="room") {
    friendRoom_=str(t,"room");
    // Room ids are lower case. A typed one may not be.
    if (byCode) {
      friendRoom_=upperCode(friendRoom_);
      if (!shortRoom(friendRoom_)) return badOptions("Enter a four-letter room code or the full room code.");
    } else friendRoom_=roomLower(friendRoom_);
    req.str("room",friendRoom_);
  }
  wipe(request_); request_=req.text(); requestType_="mpTicket";
  if (guest() && !guestRequest()) return;
  rematchTries_=rematch?0:-1;
  if (byCode) waitUntil_=loop_.now()+(direct?10:30)*60000;
  if (direct) directUntil_=waitUntil_;
  codeSearch_=byCode || (mode=="room" && (codeSeat_ || (!codeRoom_.empty() && friendRoom_==codeRoom_)));
  if (mode=="room" && !hostedRoom_.empty() && friendRoom_==hostedRoom_) {
    std::lock_guard lock(snapshot_);
    creatingRoom_=true;
    codeSearch_=true;
  }
  if (mode=="room") { std::lock_guard lock(snapshot_); openRoom_=roomLower(friendRoom_); }
  // An agent's test copy names the pool its search is tagged with (the user agent carries it, agent_test.hpp), so a
  // run's log shows which seats it can meet. Real players have no test label: nothing is logged for them.
  if (const char* label=std::getenv("YOUGAME_TEST_LABEL"); label && *label) {
    const std::string ua=onlineUserAgent(label,std::getenv("YOUGAME_TEST_POOL")), mark=" YouGameTestPool/";
    const auto at=ua.find(mark);
    platform_.log("YouGame online: test search ("+mode+"), "+requestType_+", pool "+(at==std::string::npos? std::string("none") : ua.substr(at+mark.size())));
  }
  // In auto mode only the selected broker may receive the guest's private seed.
  // A signed-in code seat's ticket names the session that will sign the result.
  if (!automatic_ && (mode=="queue" || guestRoom() || (accountCode() && !accountDirect()) || active_.omc1())) findKey(pair!=nullptr);
  if (pair && (findSeed_.empty() || publicKey(findSeed_)==str(*pair,"partner")))
    return badOptions("Exchange new session keys before searching as a pair.");
  if (!automatic_ && t.flag("joint_pool")==true && findSeed_.empty()) return fail("Couldn't make the match's signing key.");
  finding_=true; helloTries_=0; helloAt_=0;
  accountUntil_=loop_.now()+8000;
  show(codeRoom() || (mode_=="room" && allowGuest_)?"room":"queue",searchText_);
  hello();
}
bool Match::guestRequest() {
  if (unhex(active_.fingerprint).size()!=32) {
    fail("This game's guest search needs its omc_fingerprint.",nullptr,"bad_options");
    return false;
  }
  auto req=parse(request_);
  const auto add=[&](const char* key,const std::string& value){ req.object.emplace_back(key,parse(json::quote(value))); };
  if (req.get("direct") && !req.get("connect_code")) {
    const auto own=upperCode(str(parse(target_),"connect_code"));
    if (!connectCode(own)) {
      fail(own.empty()?"Sign in to YouGame or enter your own connect code.":"That isn't a connect code (like ABCD#123)",nullptr,"bad_code");
      return false;
    }
    add("connect_code",own);
  }
  if (guestRoom() && req.get("room")) {
    friendRoom_=friendRoom_.size()==4?upperCode(friendRoom_):roomLower(friendRoom_);
    if (!Rooms::validCode(friendRoom_) && !shortRoom(friendRoom_)) {
      fail("Enter a four-letter room code or the full room code.",nullptr,"bad_options");
      return false;
    }
    for (auto& [key,value]:req.object) if (key=="room") value.string=friendRoom_;
  }
  add("profile",active_.profile.empty()?active_.slug+"@0":active_.profile);
  if (!active_.selected.pool.empty()) add("name",active_.selected.pool);
  if (const auto ch=str(parse(target_),"channel"); !roomLobby_ && !ch.empty()) add("channel",ch);
  if (const auto player=queueName(str(parse(target_),"player_name")); !player.empty()) add("player_name",player);
  request_=dump(req); requestType_="omcQueue";
  return true;
}

// A signed-in search by code is a private ticket. The site refuses an own connect code
// here because it reads the player's code from the account.
void Match::directRequest() {
  auto req=parse(request_);
  req.object.erase(std::remove_if(req.object.begin(),req.object.end(),[](const auto& field){
    const auto& k=field.first;
    return k=="connect_code" || k=="queue" || k=="public" || k=="visibility";
  }),req.object.end());
  req.object.emplace_back("queue",parse("\"private\""));
  req.object.emplace_back("public",parse("false"));
  req.object.emplace_back("visibility",parse("\"invite\""));
  request_=dump(req);
}

// Whether the site answered this search by code. An older one can answer with another match.
bool Match::codeAnswered(const V& result) const {
  if (directUntil_) return result.flag("direct_code")==true;
  const auto req=parse(request_);
  const bool create=req.flag("create_room")==true;
  const auto asked=str(req,create?"room_code":"room");
  if (Rooms::validCode(asked)) return str(result,"room")==asked;
  if (create && asked.empty()) {
    const auto code=str(result,"room_code");
    return result.flag("create_room")==true && shortRoom(code) && !externalRoom(code);
  }
  return upperCode(str(result,"room_code"))==asked && (!create || result.flag("create_room")==true);
}

// The page's hello.account is a game pseudonym. A local
// app can omit it, in which case only an identified ticket can tell us.
// Never compare a browser player id, alias seat, or display name.
void Match::compareAppAccount(const std::string& pseudo,const std::string& accountId) {
  if (!automatic_ || withoutApp_ || mismatchLogged_ || (pseudo.empty() && accountId.empty()) ||
      active_.slug.empty() || active_.slug.size()>80 ||
      active_.slug.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=std::string::npos) return;
  const auto key=(active_.staging?"https://staging.yougame.co/":"https://yougame.co/")+active_.slug;
  std::string record;
  if (!platform_.readStored(key,loop_.now(),record,true)) return;
  const auto saved=str(parse(record),"id");
  if (saved.rfind("u-",0)!=0 || saved.size()<=2) return;
  if (!pseudo.empty()) {
    auto bytes=sha256("yougame-game-id:v1:account:"+active_.slug+":"+saved.substr(2)).substr(0,16);
    bytes[6]=char((bytes[6]&15)|64);
    bytes[8]=char((bytes[8]&63)|128);
    auto uuid=matchHex(bytes);
    for (auto i:{20,16,12,8}) uuid.insert(i,"-");
    if (pseudo==uuid) return;
  } else if (saved==accountId) return;
  platform_.log("YouGame: using the app account. The game's saved account is different.");
  mismatchLogged_=true;
}

// Resolve once, before asking for a seat or ticket. Never move a running search
// to another broker, or infer sign-out from a private or pending player name.
bool Match::chooseAccount(const V& result) {
  if (!automatic_ || guest()) return true;
  if (!withoutApp_) {
    // Only a game started on its own is told signedIn. One the app started keeps to the app, which carries its network:
    // it never becomes this library's own player or a guest.
    if (result.flag("signedIn")==false) {
      localAccount_=true;
      forgetPlayer();
      hello(); // localSend reaches Host even while the signed-out app stays attached
      return false;
    }
    compareAppAccount(str(result,"account"),"");
    return true;
  }
  localAccount_=true;
  // The computer didn't let us read it. Each new look can ask the player again, so only their next search does.
  if (result.flag("storePending")==true && result.flag("storeDamaged")==true) {
    fail("Your saved sign-in is damaged. Choose Sign in again.",nullptr,"damaged_sign_in");
    return false;
  }
  if (result.flag("storePending")==true && result.flag("storeUnread")==true) {
    fail(STORE_UNREAD,nullptr,"busy");
    return false;
  }
  if (result.flag("storePending")==true) {
    // Another copy still holds the sign-in store. Unread isn't signed out, so this never picks a guest seat.
    if (loop_.now()>=accountUntil_) fail("YouGame is busy. Try again in a moment.",nullptr,"busy");
    else accountRetry_=std::min(accountUntil_,loop_.now()+100);
    return false;
  }
  if (result.flag("signedIn")==true) return true;
  // Without an account a Direct search needs the player's own code.
  if (!allowGuest_ || (directUntil_ && !parse(request_).get("connect_code"))) {
    fail("Sign in to YouGame to play online.",nullptr,"signedOut");
    return false;
  }
  active_.guest=true;
  return guestRequest();
}

void Match::hello() {
  helloAt_=loop_.now(); ++helloTries_;
  ask("hello",Object().str("game",active_.slug).str("version",active_.version).str("engine","native").num("connects",1).text(),[this](const V& a){
    const auto* r=a.get("result");
    if (a.flag("ok")!=true || !r) {
      // No app and no slug: the in-process host refuses at once ("Say which game this is."); say so now, not in 30 s.
      if (finding_ && active_.slug.empty() && str(a,"code")=="badRequest") fail(NO_SLUG,nullptr,"bad_options");
      return;
    }
    withoutApp_=r->flag("app")==false;
    if (const auto* g=r->get("game"); g && active_.slug.empty()) {
      active_.slug=g->str("slug").value_or("");
      if (active_.version.empty()) active_.version=g->str("version").value_or("");
      if (config_.slug.empty()) config_.slug=active_.slug;
      if (config_.version.empty()) config_.version=active_.version;
      // The token stays in every build linking this code, static links included: YouGame's upload check looks for
      // it to tell a library that waits for the app's answer from one that refused before asking.
      if (!active_.slug.empty()) platform_.log("YouGame online: the app named this game (yougame_online_find_waits_for_app)");
    }
    if (finding_ && active_.slug.empty()) return fail(NO_SLUG,nullptr,"bad_options");
    if (finding_ && signedTeamRoom()) {
      // The app page can identify the account without a separate signedIn field.
      const auto account=str(*r,"account");
      const bool signedIn=r->get("signedIn") ? r->flag("signedIn")==true : !account.empty();
      if (withoutApp_ || !signedIn || account=="guest" ||
          (r->get("playerPending") && r->flag("playerPending")!=false))
        return fail("Sign in to YouGame to join a team room.",nullptr,"signedOut");
      const auto* modes=r->get("omcMenuModes");
      if (!r->integer("omcNativeRooms",1,1) || !modes ||
          std::none_of(modes->array.begin(),modes->array.end(),[](const V& v){ return v.string=="room-2v2"; }))
        return fail("Team rooms aren't available for this copy.",nullptr,"search_unavailable");
    }
    if (finding_ && !chooseAccount(*r)) return;
    if (finding_ && codeSeat_ && codeSeat_->guest!=guest())
      return fail("Use the same player to rejoin this room.",nullptr,"room_player");
    if (finding_ && randomTeams() && !guest() && !r->integer("omcNativeTeams",1,1))
      return fail("Update YouGame to play this mode.",nullptr,"app_update_required");
    if (finding_ && accountSet() && !withoutApp_ && cupSet() && !r->integer("omcCup",1,1))
      return fail("Update YouGame to play tournament matches.",nullptr,"app_update_required");
    if (finding_ && accountSet() && !withoutApp_ && !cupSet() && !r->integer("omcNativeRanked",1,1))
      return fail("Update YouGame to play Ranked.",nullptr,"app_update_required");
    if (finding_ && !guest() && parse(target_).flag("joint_pool")==true && !str(parse(target_),"channel").empty())
      return fail("Only guest queues can choose a channel.",nullptr,"bad_options");
    // Bind a signed-in code seat to the same session that will sign the result.
    if (finding_ && automatic_ && findSeed_.empty() &&
        (mode_=="queue" || guestRoom() || (accountCode() && !accountDirect()) || active_.omc1())) {
      findKey();
      if (parse(target_).flag("joint_pool")==true && findSeed_.empty()) return fail("Couldn't make the match's signing key.");
    }
    const auto* b=r->get("netBroker");
    const auto brokerMode=b? str(*b,"mode"):"";
    broker_=brokerMode=="internet" || brokerMode=="yougame";
    links_=b && b->get("direct") && b->get("direct")->type==V::Type::Object;
    if (guest()) forgetPlayer(); else readPlayer(*r);
    if (const char* label=std::getenv("YOUGAME_TEST_LABEL"); label && *label) {
      const auto* p=r->get("player");
      const auto name=p?str(*p,"name"):"";
      const char* state=!p?"missing":p->type==V::Type::Null?"null":name.empty()?"empty":name=="Player"?"neutral":"named";
      platform_.log(std::string("YouGame online: test hello player=")+state+
          " pending="+(r->flag("playerPending")==true?"yes":"no")+
          " shared="+(r->flag("nameShared")==true?"yes":r->flag("nameShared")==false?"no":"unknown")+
          " launch="+(playerName_.empty() || playerName_=="Player"?"neutral":"named"));
    }
    if (finding_ && automatic_ && !localBroker() && r->flag("signedIn")==true && !broker_) {
      // Signed in, but the app isn't ready to carry the game yet. Never a guest: the player's own settings, such as who
      // may watch, would silently stop applying.
      if (loop_.now()<accountUntil_) { accountRetry_=std::min(accountUntil_,loop_.now()+500); return; }
      return askWhyNotReady();
    }
    if (finding_ && !withoutApp_ && !broker_) {
      platform_.log("YouGame online: the YouGame app gave this build no network access for online play "
                    "(its yougame-native.json needs \"net\": \"yougame\"; a test build also needs online turned on)");
      return fail(ONLINE_UNAVAILABLE);
    }
    // A private client or a cached stdio hello can be the first place we see the invitation.
    if (finding_ && broker_ && !withoutApp_ && !guest() && mode_=="queue" && !cupSet() && parse(target_).flag("joint_pool")!=true &&
        !str(*r,"room").empty() && claimHelloRoom())
      return find("room",config_.roomTarget(*r));
    if (finding_ && broker_) begin();
  },5000);
}
// The app gives an old copy no network and doesn't say why. A ticket request still reaches the site, which does.
// Only a question: no room, code or key goes with it, and a ticket it brings is never played on.
void Match::askWhyNotReady() {
  finding_=false; // no more hellos, the search ends with this answer
  // The site refuses a private group's own mode here before it looks at the version.
  auto mode=active_.selected;
  if (active_.namedMesh())
    for (const auto& other:active_.modes) if (other.pool.rfind("omc-1:",0)!=0) { mode=other; break; }
  const auto lobby=Object().num("version",1).num("minPlayers",mode.minPlayers).num("maxLocalPlayers",mode.seatsPerComputer);
  ask("mpTicket",Object().num("players",mode.players).str("mode",mode.id).flag("ranked",false).raw("lobby",lobby.text()).text(),[this](const V& a){
    const auto code=str(a,"code");
    if (a.flag("ok")!=true && (code=="update_required" || code=="old_build" || code=="build_replaced"))
      return fail(words(a),nullptr,code);
    if (const auto* r=a.get("result"); a.flag("ok")==true && r && !str(*r,"updateAvailable").empty())
      return fail("This version is out of date. Get the new one from the game's YouGame page.",nullptr,"update_required");
    if (a.flag("ok")!=true && code=="app_update_required")
      return fail("Your YouGame app is out of date. Update it to play online.",nullptr,code);
    fail(ONLINE_UNAVAILABLE,nullptr,"app_not_ready");
  },10000);
}
void Match::forgetPlayer() {
  playerName_.clear(); playerId_.clear(); playerScope_.clear();
}
// A search can get its ticket before hello knows the player. The ticket names this seat as the room does.
std::string Match::accountName() const {
  if (!playerName_.empty() || nameHidden_) return playerName_;
  const auto* player=ticket_.get("player");
  const auto name=player?str(*player,"name"):"";
  return name.find_first_not_of(" \t\r\n")==std::string::npos?"":name;
}
void Match::readPlayer(const V& hello) {
  nameHidden_=hello.flag("nameShared")==false;
  const auto* player=hello.get("player");
  const auto id=player?str(*player,"id"):"";
  const auto account=str(hello,"account");
  if (hello.flag("signedIn")==false || hello.flag("nameShared")==false ||
      (hello.get("account") && account.empty())) return forgetPlayer();

  // The local channel binds a connection to one account. A fresh answer page may still be
  // loading when Find asks again, but its ticket must pass that binding before play can start.
  // Other transports need an explicit account or player id to reuse a name.
  std::string scope;
  if (!account.empty()) scope="account:"+account;
  else if (hello.flag("signedIn")==true && hello.str("started")=="outside" && hello.str("host")=="app")
    scope="channel:"+active_.slug;
  else if (!id.empty()) scope=(withoutApp_?"host:":"app:")+id;
  if (scope.empty() || scope!=playerScope_ || (!id.empty() && id!=playerId_)) forgetPlayer();
  if (hello.flag("playerPending")==true || !player) return;
  const auto name=str(*player,"name");
  if (name.find_first_not_of(" \t\r\n")==std::string::npos) return;
  playerScope_=scope; playerId_=id; playerName_=name;
}
void Match::begin() {
  finding_=false;
  if (mode_=="invite") {
    ask("mpFriend",Object().num("players",active_.selected.players).str("mode",active_.selected.id).text(),[this](const V& a){
      if (a.flag("ok")!=true) { if (str(a,"code")=="cancelled") return cancel(); return failAnswer("mpFriend",a); }
      const auto* r=a.get("result"); const auto room=r? r->str("code").value_or(str(*r,"room")):"";
      if (room.empty()) return fail("YouGame didn't name a friend's room.");
      friendRoom_=room;
      auto req=parse(request_); req.object.emplace_back("room",parse(json::quote(room))); request_=dump(req);
      requestType_="mpFriendRoom"; ticket();
    },600000);
  } else {
    // The app's page proves the invited room first.
    if (accountCode()) directRequest();
    if (codeRoom()) show("room",searchText_);
    else if (mode_=="room" && !withoutApp_) requestType_="mpFriendRoom";
    ticket();
  }
}
static int ticketDelay(const V& answer) {
  return int(std::max(answer.integer("retryAfter",1,86400).value_or(0),
                      answer.integer("retry_after",1,86400).value_or(0)));
}
// Both the site and Rooms check admission. Only a recovering room asks us to
// wait. Keep the same Find and let cancellation invalidate the scheduled retry.
void Match::roomRefused(const V& a) {
  if (str(a,"code")=="room_mode" && shortRoom(friendRoom_)) {
    // The app can forward the site's mode directly. Never start another Find here.
    const auto other=a.str("room_mode").value_or(str(a,"mode"));
    if (other!=active_.selected.id && (other=="2v2" || other=="unranked" || other=="ffa")) {
      cancel();
      return show("idle",str(a,"error"),str(a,"error"),"room_mode",false,other);
    }
  }
  // An account's first answer can say that this build has no Direct. Asking again won't change that.
  const bool never=accountDirect() && friendRoom_.empty() && phase_!="waiting";
  if (str(a,"code")=="no_room" && !never && retryDirect(a)) return;
  constexpr int gaps[]={500,1000,1500,2000};
  if (str(a,"code")=="no_room" && !droppedAt_ && rematchTries_>=0 && rematchTries_<4) {
    busyAt_=loop_.now()+gaps[rematchTries_++];
    return;
  }
  const int delay=ticketDelay(a);
  const int wait=delay?delay:3;
  const auto retry=loop_.now()+wait*1000;
  if (a.flag("retryBusy")==true && busyRetries_<5 && busySeconds_+wait<=15 &&
      (!droppedAt_ || retry<droppedAt_+20000)) {
    ++busyRetries_;
    busySeconds_+=wait;
    busyAt_=retry;
    return;
  }
  retryAfter_=delay;
  const auto error=str(a,"error");
  const auto text=error.empty()?words(a):error;
  if (str(a,"code")=="removed") return fail(text,nullptr,"removed");
  roomEnded(text,str(a,"code"));
}
// The room is over for this seat. Before the match the game gets the reason. During one its direct link may
// still be fine, and the driver ends it: only the room, and a link relayed through it, stop.
void Match::roomEnded(const std::string& text,const std::string& code) {
  if (phase_!="matched") return fail(text,nullptr,code);
  if (!roomGone_) platform_.log("YouGame: the match's room is over ("+statusCode(code)+")");
  { std::lock_guard lock(snapshot_); roomOpen_=false; }
  roomGone_=true; droppedAt_=rejoinAt_=busyAt_=0;
  if (rr_ && omc_rr_relaying(rr_)) omc_rr_end(rr_);
}
void Match::showRoomCodes(const V& result) {
  std::lock_guard lock(snapshot_);
  roomOpen_=false;
  openRoom_=str(result,"room");
  openAlias_.clear();
  roomStatus_=",\"room\":"+json::quote(openRoom_);
  if (auto code=result.str("room_code")) {
    if (!creatingRoom_) roomStatus_+=",\"room_code\":"+json::quote(*code);
    openAlias_=roomLower(*code);
    if (result.flag("code_shared")==true) roomStatus_+=",\"code_shared\":true";
  }
  if (creatingRoom_ && runningFind_==requestedFind_ && Rooms::validCode(openRoom_)) {
    if (openAlias_.empty() && openRoom_==hostedRoom_) {
      // Only a fresh Find by long id can reuse the old code. A guest
      // renewal asked for the code explicitly and must get it back.
      if (roomLower(str(parse(target_),"room"))==openRoom_) openAlias_=hostedAlias_;
      else { hostedRoom_.clear(); hostedAlias_.clear(); }
    }
    if (shortRoom(upperCode(openAlias_))) { hostedRoom_=openRoom_; hostedAlias_=openAlias_; }
  }
  // Whose room this is, for the player who typed the code.
  if (const auto* host=result.get("room_host"); host && !str(*host,"name").empty()) {
    Object shown; shown.str("name",capped(str(*host,"name"),256));
    if (const auto game=str(*host,"game"); !game.empty()) shown.str("game",capped(game,256));
    roomStatus_+=",\"room_host\":"+shown.text();
  }
}
bool Match::waitingExpired() {
  if (!waitUntil_ || loop_.now()<waitUntil_) return false;
  fail(directUntil_?"Direct search timed out. Check the code and try again.":"This room expired. Create or join a new room.",nullptr,"timeout");
  return true;
}
void Match::ticket(bool renew) {
  if (active_.omc1() && !renew && localSeats_.empty()) return portSeats();
  std::string rankedRequest;
  if (accountSet()) {
    // Put the delegated player on the ticket before opening the queue.
    // Keep this seat through acceptance, HELLO and room reconnection.
    if (!canProveSeat()) return fail("Couldn't verify the Ranked player.",nullptr,"search_unavailable");
    if (localSeats_.empty() || identity_.empty()) return seat(true);
    auto req=parse(request_);
    req.object.emplace_back("omc_player",parse(json::quote(matchHex(localSeats_[0].player))));
    rankedRequest=dump(req);
  }
  ask(requestType_,accountSet()?rankedRequest:request_,[this,renew](const V& a){
    if (waitingExpired()) return;
    const auto* result=a.get("result");
    const bool byCode=a.flag("ok")==true && result && result->flag("direct_code")==true;
    // A friend search in a shared pool goes by connect code too, once the site says so.
    if (byCode && mode_=="friend" && !renew && !directUntil_) {
      directUntil_=waitUntil_=loop_.now()+600000;
      directRequest();
    }
    const bool first=accountCode() && !renew;
    if (signedTeamRoom() && a.flag("ok")==true &&
        (!result || result->str("queue")!="private" || result->str("mode")!="2v2" ||
         !Rooms::validCode(str(*result,"room")) || !result->get("player") || str(*result->get("player"),"id").empty()))
      return fail("The team room couldn't be opened.",nullptr,"unsupported");
    if (first && directUntil_ && a.flag("ok")!=true && !directTaken(a,automatic_))
      return fail("Direct matches aren't available here yet.",nullptr,"unsupported");
    if (first && a.flag("ok")==true && (!result || !codeAnswered(*result)))
      return fail(directUntil_?"Direct matches aren't available here yet.":"The room couldn't be opened. Try again later.",nullptr,"unsupported");
    // The app passes on the site's own answer. The library's host says waiting.
    const bool siteWaiting=first && result && str(*result,"code")=="waiting" && str(*result,"ticket").empty();
    if (waitUntil_ && result && (result->flag("waiting")==true || siteWaiting) && a.flag("ok")==true) {
      if (result->get("room")) showRoomCodes(*result);
      busyAt_=loop_.now()+1000*std::max(5,ticketDelay(*result));
      return show("waiting",searchText_);
    }
    if (a.flag("ok")!=true && str(a,"code")=="busy" && str(a,"error")==STORE_UNREAD) {
      if (renew) return rejoin();
      // End the search even for callers that only consume next() events.
      return fail(STORE_UNREAD,nullptr,phase_=="waiting"?"store_unread":"busy");
    }
    if (a.flag("ok")!=true && codeRoom()) {
      const auto code=str(a,"code");
      if (waitUntil_ && !renew && (code=="unreachable" || code=="noAnswer" || code=="timeout" || code=="rate" ||
          (code=="busy" && (directUntil_ || phase_=="waiting")))) {
        // Keep the original deadline even when several players share a network.
        busyAt_=loop_.now()+1000*std::max(5,ticketDelay(a));
        return show("waiting",searchText_);
      }
      // A request limit is no answer about the seat, and its wait outlasts the room's hold: keep the usual steps.
      if (renew && (str(a,"code")=="unreachable" || str(a,"code")=="noAnswer" || str(a,"code")=="rate")) return rejoin();
      return roomRefused(a);
    }
    if (a.flag("ok")!=true && !renew) {
      if (cupSet() && str(a,"code")=="search_unavailable")
        return fail("Tournament matches are unavailable.",nullptr,"search_unavailable");
      if (accountSet() && str(a,"code")=="search_unavailable")
        return fail("Ranked is unavailable.",nullptr,"search_unavailable");
      if (str(a,"code")=="cancelled") return cancel();
      // Only the app's answer page for a game it did not start proves a room (mpFriendRoom); the page of a game the
      // app started answers "Unknown request", and there the room's in-app ticket is the way in (the app's own join
      // push: "join, then its in-app ticket"). So that one refusal asks mpTicket once instead.
      if (requestType_=="mpFriendRoom" && str(a,"error").rfind("Unknown request",0)==0) {
        requestType_="mpTicket"; return ticket();
      }
#ifdef BO_YOUGAME_CARD
      if (withoutApp_ && str(a,"code")=="signedOut")
        return fail("Open the YouGame app to sign in.",nullptr,"signedOut");
#else
      // A Find with "ask_sign_in": false (a game's silent search beside its own) never opens a sign-in.
      if (!guest() && !rankedSet() && !automatic_ && str(a,"code")=="signedOut" && withoutApp_ && !signing_ && parse(target_).flag("ask_sign_in")!=false) {
        localSeats_.clear(); signing_=true; show("signing_in","Sign in to YouGame in your browser...");
        ask("signIn","{}",[this](const V& result){
          if (result.flag("ok")!=true && str(result,"code")=="declined") return cancel();
          if (result.flag("ok")!=true) return failAnswer("signIn",result);
          const auto* r=result.get("result"); const auto* c=r?r->get("code"):nullptr;
          const bool opened=r && r->flag("opened")==true;
          if (c) show("signing_in",std::string(opened?"Sign in to YouGame in your browser. No browser? ":"")+"Open "+str(*c,"verify_url")+" and enter the code "+str(*c,"user_code"));
        });
        return;
      }
#endif
      return failAnswer(requestType_,a);
    }
    // An older site can ignore the room and return a public ticket through either broker.
    if (!guest() && !first && (mode_=="room" || mode_=="invite") && a.flag("ok")==true &&
        (!result || str(*result,"room")!=friendRoom_)) {
      if (phase_=="matched") return rejoin();
      return fail("The room couldn't be opened. Try again later.",nullptr,"unsupported");
    }
    if (a.flag("ok")!=true || !result || str(*result,"ticket").empty() ||
        (renew && str(*result,"ticket")==str(ticket_,"ticket"))) {
      if (phase_=="matched" || (renew && (codeRoom() || roomLobby_))) {
        platform_.log("YouGame: no fresh room ticket; trying again");
        return rejoin();
      }
      return failMatch("Couldn't get a ticket for the room.");
    }
    // An older site can accept a new pool name but issue an ordinary ticket.
    if (cupSet() && !cupTicket(*result))
      return fail(cupError("update_required"),nullptr,"update_required");
    if (rankedSet() && !cupSet() && (str(*result,"mode")!="bo3" || result->flag("bo3")!=true ||
        (accountSet() && (str(*result,"url").empty() || str(*result,"queue")!="casual" ||
        !str(*result,"room").empty() || !result->get("player") || str(*result->get("player"),"id").empty()))))
      return fail(accountSet()?"Ranked is unavailable.":"Ranked isn't available right now",nullptr,"search_unavailable");
    if (randomTeams() && !guest()) {
      const auto target=parse(target_);
      const auto* pair=target.get("pair");
      if (result->str("mode")!="2v2" || result->str("queue")!="casual" || !str(*result,"room").empty() ||
          (pair && result->str("pair")!=pair->str("id")))
        return fail("This team search isn't available right now.",nullptr,"search_unavailable");
    }
    if (const auto* player=result->get("player"); player && !result->get("branch")) {
      const auto user=str(*player,"user"), id=str(*player,"id");
      compareAppAccount("",!user.empty()?"u-"+user:id.rfind("u-",0)==0?id:"");
    }
    if (active_.omc1() && guest() && !guestSeats(*result)) return meshAbort(true);
    // Joint-pool admission ends here. Never join a second queue or put this
    // Find's seed in a legacy match ticket for the game driver.
    if (parse(target_).flag("joint_pool")==true) {
      const auto verified=poolProgram(str(*result,"ticket"));
      const auto sha=verified.empty()?platform_.programSha256():verified;
      if (unhex(sha).size()!=32) return fail("Couldn't identify the program for this search.");
      auto admitted=std::make_shared<PoolFind>(PoolFind{
        std::make_shared<OmcSession>(findSeed_),str(*result,"ticket"),active_.slug,
        active_.selected.pool,active_.selected.id,active_.profile.empty()?active_.slug+"@0":active_.profile,
        lower(active_.fingerprint),str(parse(target_),"channel"),
        verified.empty()?"declared:"+lower(sha)+":0":"verified:"+verified,
        active_.engineRelease,guest(),loop_.now(),localAccount_,!guest() && !withoutApp_});
      wipe(findSeed_); wipe(request_);
      std::lock_guard lock(snapshot_);
      if (runningFind_==requestedFind_) poolFind_=std::move(admitted);
      return;
    }
    if (codeRoom()) {
      const auto* player=result->get("player");
      // A guest's id is new for each request. An account keeps its own.
      const auto id=player && !guest()?str(*player,"id"):"";
      if (codeSeat_ && !codeSeat_->player.empty() && !id.empty() && codeSeat_->player!=id)
        return roomEnded(parse(request_).get("direct")?"The YouGame account changed. Search again.":
                                                       "Use the same player to rejoin this room.","room_player");
      if (!codeSeat_ || !id.empty()) codeSeat_=CodeSeat{guest(),id};
    }
    if (guestRoom() && renew && parse(request_).get("room_code")) showRoomCodes(*result);
    if (codeRoom() && !renew) {
      // Never recreate a room or repeat a Direct lookup on reconnect.
      friendRoom_=str(*result,"room");
      if (!Rooms::validCode(friendRoom_)) return fail("The room could not be opened.",nullptr,"unsupported");
      if (accountCode()) codeRoom_=friendRoom_;
      if (waitUntil_) {
        auto req=parse(request_);
        req.object.erase(std::remove_if(req.object.begin(),req.object.end(),[this](const auto& field){
          const auto& k=field.first;
          // Only the creator supplied room_code. Keep it with this same
          // identity and the long room id to reopen the code on return.
          // For an account the seat alone does that.
          return (k=="room_code" && !guest()) || k=="direct" || k=="connect_code" || k=="opponent_game" || k=="create_room" || k=="room";
        }),req.object.end());
        req.object.emplace_back("room",parse(json::quote(friendRoom_)));
        wipe(request_); request_=dump(req);
        for (auto& [k,v]:req.object) if (k=="omc_seed") wipe(v.string);
        waitUntil_=0;
      }
      showRoomCodes(*result);
    }
    ticket_=*result; ticketAt_=loop_.now();
    if (!str(ticket_,"updateAvailable").empty()) newerVersion(true); // the site lets this older copy play
    if (renew) return connect(room_.empty()?friendRoom_:room_);
    const bool inRoom=mode_=="friend" || !str(ticket_,"room").empty() || !friendRoom_.empty();
    if (inRoom && friendRoom_.empty()) friendRoom_=str(ticket_,"room");
    show(inRoom?"room":"queue",searchText_); roomAt_=loop_.now();
    // Finish seat zero before starting Rooms' proposal clock. When reconnecting
    // after accept, keep the exact seat that answered the pending proposal.
    if (!active_.omc1() && !accountSet() && accepted_.empty()) {
      if (!inRoom && canProveSeat()) return seat(true);
      seat();
    }
    connect(accountCode()?friendRoom_:"");
  },renew?3000:30000);
}
// A queue Find makes its match's session key before the ticket and puts the public key on it (omc_session), so the
// site can sign it into the go and link the receipt signed with it to this seat (a test build has no voucher to link
// it by). A rejoin still belongs to this seat. A new Find makes a new key.
void Match::findKey(bool paired) {
  wipe(findSeed_);
  if (paired) {
    std::lock_guard lock(snapshot_);
    if (runningFind_==requestedFind_) findSeed_.swap(submittedPairSeed_);
  } else findSeed_=platform_.random(32);
  if (findSeed_.size()!=32) wipe(findSeed_);
  auto req=parse(request_);
  req.object.erase(std::remove_if(req.object.begin(),req.object.end(),[](const auto& kv){ return kv.first=="omc_session"; }),req.object.end());
  req.object.erase(std::remove_if(req.object.begin(),req.object.end(),[](const auto& kv){ return kv.first=="omc_seed"; }),req.object.end());
  if (!findSeed_.empty()) req.object.emplace_back("omc_session",parse(json::quote(publicKey(findSeed_))));
  // A guest search's request signs with the key itself (the in-process host only: guest lines never leave this process).
  if (!findSeed_.empty() && guest()) { auto h=matchHex(findSeed_); req.object.emplace_back("omc_seed",parse(json::quote(h))); wipe(h); }
  wipe(request_); request_=dump(req);
  for (auto& [k,v]:req.object) if (k=="omc_seed") wipe(v.string);
}
bool Match::Delegation::verified(const std::string& profile,const std::string& pub,uint8_t index) const {
  const auto bytes=omcDelegationBytes(profile,pub,index,expiry);
  const auto data=[](const std::string& s){return reinterpret_cast<const uint8_t*>(s.data());};
  return player.size()==32 && signature.size()==64 &&
         crypto_ed25519_check(data(signature),data(player),data(bytes),bytes.size())==0;
}
// The in-process guest broker may have re-signed after a clock refusal.
// Validate the whole set before replacing the original Find's delegations.
bool Match::guestSeats(const V& result) {
  const auto skew=result.integer("omc_skew",-999999999999LL,999999999999LL);
  const auto* rows=result.get("omc_seats");
  if (!skew || !rows || rows->array.size()!=localSeats_.size()) return false;
  const auto now=loop_.wall()/1000+*skew;
  if (now<=0) return false;
  const auto pub=OmcSession(findSeed_).publicKey();
  const auto profile=active_.profile.empty()?active_.slug+"@0":active_.profile;
  auto seats=localSeats_;
  for (size_t i=0;i<seats.size();++i) {
    auto& seat=seats[i];
    const auto& row=rows->array[i];
    if (seat.player!=unhex(str(row,"player"))) return false;
    seat.expiry=row.integer("notAfter",now,now+86400).value_or(0);
    seat.signature=unhex(str(row,"delegation"));
    if (!seat.expiry || !seat.verified(profile,pub,uint8_t(i))) return false;
  }
  guestSkew_=*skew;
  localSeats_=std::move(seats);
  updateSeatRequest(); // renewals must use the same rows as acceptance
  return true;
}
// Commit T names every player, so get the delegations before asking for a ticket.
// The app knows whether another local seat is signed in. An old app may always
// sign seat zero. Never attribute that answer to another player.
void Match::portSeats() {
  if (findSeed_.size()!=32) return fail("Couldn't make the match's signing key.");
  const auto pub=unhex(publicKey(findSeed_));
  const auto profile=active_.profile.empty()?active_.slug+"@0":active_.profile;
  const auto index=uint8_t(localSeats_.size());
  auto body=Object().str("profile",profile).str("session",matchHex(pub)).num("seat",index);
  if (guest() || (index && withoutApp_)) body.flag("guest",true);
  ask("playerSeat",body.text(),[this,index,pub,profile](const V& a){
    if (str(a,"code")=="damaged_player_key") return failAnswer("playerSeat",a);
    const auto now=uint64_t(loop_.wall()/1000);
    Delegation seat;
    if (const auto* r=a.get("result"); r && a.flag("ok")==true) {
      seat.player=unhex(str(*r,"player"));
      seat.signature=unhex(str(*r,"delegation"));
      seat.expiry=r->integer("notAfter",1,9007199254740991LL).value_or(0);
      if (auto v=str(*r,"voucher"); v.size()<=2048) seat.voucher=unhex(v);
    }
    // The account's own seat is in order, so this PC's clock is what's off. Rooms and the driver need the right time.
    if (!guest() && seat.verified(profile,pub,index) && (seat.expiry<now || seat.expiry>now+86400))
      return fail(CLOCK_OFF,nullptr,"clock");
    // A guest broker may already know the site's clock from a previous
    // search. Check the expiry with that offset in guestSeats().
    if (!seat.verified(profile,pub,index) || (!guest() && (seat.expiry<now || seat.expiry>now+86400)) ||
        std::any_of(localSeats_.begin(),localSeats_.end(),[&](const auto& old){return old.player==seat.player;})) {
      if ((randomTeams() && !guest()) || signedTeamRoom())
        return fail("Couldn't verify the team player.",nullptr,"search_unavailable");
      auto seed=platform_.random(32);
      OmcSession player(seed); wipe(seed);
      if (!player.ok()) return fail("Couldn't make a player key.");
      seat.player=player.publicKey(); seat.expiry=now+43200; seat.voucher.clear();
      seat.signature=player.sign(omcDelegationBytes(profile,pub,index,seat.expiry));
    }
    localSeats_.push_back(std::move(seat));
    if (int(localSeats_.size())<active_.seats) return portSeats();
    updateSeatRequest();
    ticket();
  },4000);
}
void Match::updateSeatRequest() {
  std::string rows="[";
  for (const auto& s:localSeats_) {
    if (rows.size()>1) rows+=',';
    rows+=Object().str("player",matchHex(s.player)).num("notAfter",s.expiry).str("delegation",matchHex(s.signature)).text();
  }
  auto req=parse(request_);
  const auto put=[&](const char* k,const std::string& raw){
    for (auto& [key,value]:req.object) if (key==k) { value=parse(raw); return; }
    req.object.emplace_back(k,parse(raw));
  };
  const bool casual=randomTeams() && !guest();
  if (casual) {
    put("local_players","1");
    // Public tickets carry just the player and session keys. Keep the
    // delegation for the signed acceptance, off the app's ticket request.
    if (const auto* pair=req.get("omc_pair")) {
      const auto id=str(*pair,"id"), partner=str(*pair,"partner");
      const auto sig=OmcSession(findSeed_).sign(omcPairBytes(id,partner));
      put("omc_pair",Object().str("id",id).str("partner",partner).str("sig",omcBase64(sig)).text());
    }
  } else {
    if (signedTeamRoom() && parse(target_).flag("room_ready")==true) put("room_ready","true");
    put("omc_major","1"); put("omc_minor",std::to_string(active_.maxMinor));
    put("local_players",std::to_string(active_.seats)); put("omc_seats",rows+"]");
  }
  if (active_.namedMesh() && (casual || !friendRoom_.empty() || req.flag("create_room")==true) &&
      active_.selected.players==4 && localSeats_.size()==1) {
    put("queue",json::quote(casual?"casual":"private"));
    put("omc_player",json::quote(matchHex(localSeats_[0].player)));
  }
  wipe(request_); request_=dump(req);
  for (auto& [k,v]:req.object) if (k=="omc_seed") wipe(v.string);
}
// Existing rooms checkIdentity format. This binds the acceptance to the
// proposal without ever giving another peer the session seed or vouchers.
std::string Match::acceptIdentity(const std::string& id,const std::string& mode,bool roomVote) const {
  OmcSession session(findSeed_);
  std::string rows="[";
  for (const auto& seat:localSeats_) {
    if (rows.size()>1) rows+=',';
    rows+=Object().str("player",omcBase64(seat.player)).num("notAfter",seat.expiry)
                  .str("delegation",omcBase64(seat.signature)).text();
  }
  auto identity=Object().str("session",omcBase64(session.publicKey()))
      .str("profile",active_.profile.empty()?active_.slug+"@0":active_.profile)
      .str("fingerprint",omcBase64(unhex(active_.fingerprint))).str("mode",mode)
      .raw("seats",rows+"]").str("sig",omcBase64(session.sign("yougame accept1"+unhex(id))));
  // Rooms accepts exactly six fields. Engine release is a queue extension.
  if (!roomVote && active_.omc1() && active_.engineRelease) identity.str("engine_release",*active_.engineRelease);
  return identity.text();
}
std::string Match::acceptFrame(const std::string& id,const std::string& mode) const {
  auto frame=Object().str("type","accept").str("proposal",id);
  if (localSeats_.empty()) return frame.text();
  frame.raw("identity",acceptIdentity(id,mode,false));
  if (active_.omc1()) frame.str("commit_digest",matchHex(offerDigest_));
  return frame.text();
}

bool Match::canProveSeat() const {
  return mode_=="queue" && active_.seats==1 && active_.selected.players==2 &&
         findSeed_.size()==32 && unhex(active_.fingerprint).size()==32;
}

void Match::seat(bool openQueue) {
  // A reconnect can replace a held queue's refresh before its reply arrives.
  if (seatRequest_) pending_.erase(std::exchange(seatRequest_,0));
  localSeats_.clear();
  wipe(identity_); wipe(sessionSeed_); voucher_.clear();
  // The key the Find's ticket named, for every seat this Find takes (a requeue keeps its ticket); else a fresh one.
  sessionSeed_=findSeed_.size()==32? findSeed_:platform_.random(32);
  if (sessionSeed_.size()!=32) {
    if (mode_!="queue") return fail("Couldn't make the match's signing key.");
    // A missing Find key also rules out a proof. Let the driver play as a guest.
    return;
  }
  const auto pub=publicKey(sessionSeed_);
  // playerSeat's existing profile default is useful to any game; a fingerprint/pool may be a
  // compatibility label rather than an OMC profile, so don't substitute either for the profile.
  const auto profile=active_.profile.empty()? active_.slug+"@0":active_.profile;
  auto seatAsk=Object().str("profile",profile).str("session",pub);
  if (accountSet()) {
    seatAsk.num("seat",0);
    if (withoutApp_ && !cupSet()) seatAsk.flag("require_account",true); // a cup checks the account with its code
  }
  if (guest()) seatAsk.flag("guest",true);  // the guest key its queue request was delegated by, signed in or not
  seatRequest_=ask("playerSeat",seatAsk.text(),[this,openQueue,profile,pub](const V& a){
    seatRequest_=0;
    if (str(a,"code")=="damaged_player_key") return failAnswer("playerSeat",a);
    const auto* r=a.get("result");
    if (a.flag("ok")==true && r) {
      const auto p=unhex(str(*r,"player")), d=unhex(str(*r,"delegation"));
      if (p.size()==32 && d.size()==64) {
        std::string expires(8,'\0'); const auto at=uint64_t(r->integer("notAfter",0,9007199254740991LL).value_or(0));
        for (int i=0;i<8;++i) expires[i]=char(at>>(56-8*i));
        std::string raw; raw.reserve(sessionSeed_.size()+p.size()+expires.size()+d.size());
        raw+=sessionSeed_; raw+=p; raw+=expires; raw+=d;
        identity_=matchHex(raw); wipe(raw); voucher_=str(*r,"voucher");
        // The same delegation goes into the driver's HELLO and Rooms' proof.
        if (canProveSeat()) {
          Delegation seat{p,d,{},at};
          // playerSeat can correct its clock against the site. Rooms checks expiry on that clock.
          if (at && seat.verified(profile,unhex(pub),0)) localSeats_.push_back(std::move(seat));
        }
      }
    }
    if (accountSet()) {
      if (localSeats_.size()!=1 || (r && r->flag("testReplaySeat")==true))
        return fail("Couldn't verify the Ranked player.",nullptr,"search_unavailable");
      if (localSeats_[0].expiry<=uint64_t(loop_.wall()/1000)) return fail(CLOCK_OFF,nullptr,"clock");
      if (openQueue) return ticket();
    }
    if (identity_.empty()) {
      const auto code=str(a,"code");
      platform_.log("YouGame: no player seat for this match ("+(code.empty()?std::string("bad answer"):code)+"); playing without a signed identity.");
    }
    if (openQueue) return connect("");
    if (auto offer=std::exchange(waitingProposal_,{}); offer && phase_=="queue") return frame(*offer);
    start();
  },4000);
}
void Match::connect(const std::string& room) {
  Object req; req.str("ticket",str(ticket_,"ticket"));
  if (!room.empty()) req.str("room",room);
  if (phase_=="queue") req.flag("accept",true);
  connError_.clear(); connErrorCode_="unreachable";
  ask("netOpen",req.text(),[this](const V& a){
    const auto* r=a.get("result");
    if (queueMesh() && droppedAt_ && (a.flag("ok")!=true || !r || !r->integer("conn",1,9007199254740991LL)))
      return rejoin();
    if (mode_=="queue" && mesh_ && phase_=="room" &&
        (a.flag("ok")!=true || !r || !r->integer("conn",1,9007199254740991LL))) return meshAbort(false);
    if (a.flag("ok")!=true || !r) {
      if (phase_=="matched" && set_ && str(a,"code")=="no_ticket") { set_->gone=true; set_->until=loop_.now(); }
      if (phase_=="matched") { platform_.log("YouGame: room socket rejoin refused ("+str(a,"code")+"); trying again"); return rejoin(); }
      return failAnswer("netOpen",a);
    }
    conn_=r->integer("conn",1,9007199254740991LL).value_or(0); pingAt_=loop_.now();
    if (phase_=="queue") { retryDiffers_=false; queueHeardAt_=pingAt_; } // also bound a missing open event
    if (!conn_ && phase_=="matched") return rejoin();
    if (!conn_) return fail("Couldn't open the match's room.");
    if ((set_ || queueMesh()) && droppedAt_) welcomeUntil_=loop_.now()+5000;
  },(set_ || queueMesh()) && droppedAt_?3000:30000);
}
void Match::send(int64_t conn,const std::string& data) { if (conn) ask("netSend",Object().num("conn",conn).str("data",data).text()); }
void Match::peerSend(const std::string& k,const std::string& v) { send(conn_,Object().str("t","msg").raw("d",Object().str("k",k).str("v",v).text()).text()); }
void Match::frame(const V& f,bool held) {
  const auto t=str(f,"t"), wire=str(f,"type"), kind=t.empty()? wire:t;
  if (held) {
    if (awaitingRetry_ && kind=="retry-refused" && str(f,"proposal")==proposal_) return mismatch();
    if (kind!="cancelled" || str(f,"reason")!="didnt-start") return;
    if (f.get("proposal") && str(f,"proposal")!=proposal_) return;
    const bool differs=(comparing_ || awaitingRetry_) && retryDiffers_ && proposal(proposal_) &&
      str(f,"proposal")==proposal_ && f.flag("retry_differs")==true && loop_.now()-goAt_<comparisonLimit;
    if (awaitingRetry_ && !differs) return;
    if (phase_=="matched" && !differs && !withdrawPlacement()) return;
    if (phase_=="room" && !requeue_) tellMatchFailed("Your opponent couldn't start the match.","peer_no");
    const auto conn=std::exchange(held_,0); proposal_.clear(); requeue_=false;
    // A tournament player waits for the same opponent, and the next go names the same match.
    auto cup=cup_;
    ++generation_; endRoom(); conn_=conn; queueHeardAt_=pingAt_=loop_.now();
    if (cup) {
      cup->prior.clear(); cup->status=cup->waiting;
      std::lock_guard lock(snapshot_); cup_=cup;
    }
    show("queue",differs?"Your opponent's game is a different version. Searching again...":
         cup?searchText_:"Couldn't reach the other player. Searching again...","","",true);
    if (paused_) send(conn_,Object().str("type","pause").text());
    if (!active_.omc1()) seat();
    return;
  }
  if (phase_=="queue" && !kind.empty()) queueHeardAt_=loop_.now();
  if (phase_=="queue" && kind=="waiting") retryDiffers_=f.flag("retry_differs")==true;
  if (kind=="notice" && f.str("code")=="unsupported_version" && phase_=="queue" && randomTeams())
    return fail("Update your game to play this mode.",nullptr,"unsupported_version");
  if (kind=="notice" && f.str("code")=="other_version") {
    const auto count=f.integer("others",0,9007199254740991LL);
    std::lock_guard lock(snapshot_);
    if (count && queued_ && shownPhase_=="queue" && runningFind_==requestedFind_) otherVersion_=*count;
    return;
  }
  if (kind=="set-result") return setResult(f);
  if (kind=="room-code" && codeRoom() && f.flag("expired")==true) {
    std::lock_guard lock(snapshot_);
    roomOpen_=false; openAlias_.clear();
    if (openRoom_==hostedRoom_) { hostedRoom_.clear(); hostedAlias_.clear(); }
    roomStatus_=",\"room\":"+json::quote(openRoom_);
    return;
  }
  if (kind=="room-code" && codeRoom() && f.flag("code_shared")==true && f.flag("create_room")==true) {
    std::lock_guard lock(snapshot_);
    if (!openAlias_.empty() && roomLower(str(f,"room_code"))==openAlias_ &&
        roomStatus_.find("\"code_shared\"")==std::string::npos)
      roomStatus_+=",\"code_shared\":true";
    return;
  }
  if ((codeRoom() || roomLobby_) && kind=="kicked") {
    if (roomLobby_) closeConn(conn_);
    return fail("The host removed you from this room.",nullptr,"removed");
  }
  if (roomLobby_ && kind=="roomClosed") {
    // Retire the socket before cleanup can send a leave or void.
    closeConn(conn_);
    return fail("The host closed the room.",nullptr,"room_closed");
  }
  if (codeRoom() && !active_.omc1() && !peer_.empty()) {
    const auto* player=f.get("player");
    if ((kind=="leave" && player && str(*player,"id")==peer_ && str(f,"reason")=="left") ||
        (kind=="roomClosed" && str(f,"reason")=="host_left")) {
      // Kept until the next Find, as the game may ask only after its link has ended.
      std::lock_guard lock(snapshot_);
      roomLeft_=peerName_.empty()?"The other player":peerName_;
    }
  }
  if (codeRoom() && kind=="roomClosed") {
    // A host that left may come back to the same code (a rematch). One that closed the room won't.
    const bool left=str(f,"reason")=="host_left";
    if (!left) { roomClosed_=true; hostedRoom_.clear(); hostedAlias_.clear(); }
    return roomEnded(left?"The host left the room.":"The host closed the room.","room_closed");
  }
  if (codeRoom() && (kind=="error" || kind=="command-error") && !str(f,"error").empty()) connError_=str(f,"error"); // a 4003 follows
  if (set_ && kind=="welcome") { setWelcomed_=true; set_->until=loop_.now()+setWait; set_->goneAt=0; }
  const bool returning=codeRoom() && droppedAt_ && kind=="welcome";
  if (codeRoom() && kind=="welcome") busyRetries_=busySeconds_=0;
  // An open socket can still be refused. Only the room's welcome ends the retry.
  if (droppedAt_ && kind=="welcome") {
    platform_.log("YouGame: room socket back after "+std::to_string(loop_.now()-droppedAt_)+" ms");
    droppedAt_=welcomeUntil_=0; rejoinDelay_=0;
    if (queueMesh()) {
      // The room can replay its terminal verdict immediately after welcome.
      // Re-submit only this grant's original report, never extend its deadline.
      if (str(f,"me")!=me_) return meshAbort(true);
      if (!hosted_->queueReport.empty()) send(conn_,hosted_->queueReport);
    }
    if (set_) {
      set_->sent=false;
      flushSet();
    }
  }
  if (kind=="welcome" && codeRoom()) {
    // The server may restore an older seat id. Check this socket's own
    // roster and host, not the name or account from the ticket.
    const auto* room=f.get("room");
    const auto* roster=f.get("players");
    const auto self=str(f,"me");
    const bool seated=room && roster && !self.empty() && room->str("queue")=="private" &&
        room->str("code")==friendRoom_ &&
        std::any_of(roster->array.begin(),roster->array.end(),[&](const V& seat){
          return seat.str("id")==self && seat.flag("away")!=true;
        });
    const bool teams=signedTeamRoom();
    if (teams) {
      if (!seated || !f.get("participants") || f.get("participants")->array.empty()) return meshAbort(true);
      // Validate the room size, mode and seat map before exposing a host code.
      meshFrame(f,kind);
      if (!hosted_) return;
    }
    if (seated && self==str(f,"host")) {
      std::lock_guard lock(snapshot_);
      if (creatingRoom_ && runningFind_==requestedFind_ && openRoom_==friendRoom_ && !openAlias_.empty())
        roomOpen_=true;
    }
    if (teams) return;
  }
  if (phase_=="queue" && kind=="proposal") {
    const auto p=str(f,"id"); if (!proposal(p)) return;
    // Held (the game's own matchmaker has a proposal of its own): rooms answered this one with our pause,
    // and a decline would end the search, so it is left alone.
    if (paused_ || (!accepted_.empty() && (!resumeUntil_ || accepted_==p))) return;
    // A different proposal on the replacement socket supersedes the
    // replay window. A late go for the previous id can no longer start.
    if (resumeUntil_) { resumeUntil_=0; accepted_.clear(); }
    if (active_.omc1() && !meshOffer(f)) return meshAbort(true);
    // A held queue may propose during a seat refresh. Leave room in the
    // five-second accept window for transit and fall back to a bare accept.
    if (seatRequest_ && canProveSeat()) {
      auto& until=pending_.at(seatRequest_).until;
      until=std::min(until,loop_.now()+2000);
      waitingProposal_=f;
      return;
    }
    if (cupSet() && f.get("mode") && f.str("mode")!="cup")
      return fail(cupError("update_required"),nullptr,"update_required");
    if (accountSet() && (localSeats_.empty() || (f.get("mode") && str(f,"mode")!=active_.selected.id)))
      return fail("Ranked isn't available right now",nullptr,"search_unavailable");
    const auto mode=active_.omc1()?active_.selected.id:f.str("mode").value_or(active_.selected.id);
    send(conn_,acceptFrame(p,mode));
    resumeUntil_=0; accepted_=p; show("queue",text_); return;
  }
  if (phase_=="queue" && kind=="cancelled") {
    if (waitingProposal_ && str(*waitingProposal_,"id")==str(f,"proposal")) waitingProposal_.reset();
    // Our accepted proposal fell through (declined, or an accept timed out): back to searching.
    if (!accepted_.empty() && str(f,"proposal")==accepted_) {
      if (active_.omc1()) meshStop();
      resumeUntil_=0; accepted_.clear(); show("queue",text_);
    }
    return;
  }
  if (phase_=="queue" && (kind=="matched" || kind=="go")) {
    // Rooms may replay a go on the replacement socket, even before a waiting frame.
    const auto p=str(f,"proposal");
    if (paused_ || (kind=="go" && (accepted_.empty() || accepted_!=p))) return;
    resumeUntil_=0;
    if (!active_.omc1()) {
      // go.ticket renews room access. Only go.signedTicket belongs in HELLO.
      // The driver holds OMC_TICKET_VALUE (2048) hex digits. Never cut a signature.
      constexpr size_t maxBytes=1024;
      const auto encoded=str(f,"signedTicket");
      if (kind=="go" && !localSeats_.empty() && encoded.size()<=4*((maxBytes+2)/3)) {
        auto bytes=omcDecodeBase64(encoded);
        if (bytes.size()<=maxBytes) signedTicket_=std::move(bytes);
      }
      // A Cup receipt needs the placement and the identity it was issued to.
      if (cupSet() && (signedTicket_.empty() || identity_.size()!=272))
        return fail("YouGame couldn't verify this tournament match. Enter your code again.",nullptr,"cup_ticket");
    }
    if (rankedSet() && (kind!="go" || !f.get("set") || str(f,"ticket").empty() ||
        str(f,"ticket")==str(ticket_,"ticket") || !beginSet(f))) {
      if (cupSet()) return fail(cupError("update_required"),nullptr,"update_required");
      return fail("Ranked isn't available right now",nullptr,"search_unavailable");
    }
    room_=str(f,"room"); equiv_=equivTags(f.get("equiv"),lower(active_.fingerprint)); framed_=true;
    if (active_.omc1()) {
      if (kind!="go" || !meshCommit(f)) return meshAbort(true);
    } else {
      player_=static_cast<int>(f.integer("slot",0,1).value_or(1));
    }
    accepted_.clear();
    if (kind=="go") { closeHeld(); held_=std::exchange(conn_,0); proposal_=p; goAt_=heldPingAt_=loop_.now(); }
    else closeConn(conn_);
    roomAt_=loop_.now(); show("room","Opponent found. Starting the match...");
    if (room_.empty()) return failMatch("YouGame didn't name a match room.",true);
    // Rooms remembers a go's renewed ticket itself. Passing it explicitly also supports an app broker.
    if (!str(f,"ticket").empty()) {
      auto v=ticket_; for (auto& [k,value]:v.object) if (k=="ticket") value=parse(json::quote(str(f,"ticket"))); ticket_=std::move(v);
    } else if (loop_.now()-ticketAt_>180000) return ticket(true);
    connect(room_); return;
  }
  if (kind=="search-error" && str(f,"code")=="direct_retry" && retryDirect(f)) return;
  // Only Rooms knows whether the partner arrived.
  if (phase_=="queue" && kind=="search-error" && str(f,"code")=="pair_timeout") {
    const auto reason=str(f,"reason");
    auto error=str(f,"error");
    if (error.empty()) error="The team search ended. Please try again.";
    cancel();
    return show("idle",error,error,"pair_timeout",false,"",
                reason=="partner_missing" || reason=="no_opponents"?reason:"");
  }
  if (phase_=="queue" && kind=="search-error" && str(f,"code")=="search_expired") return searchExpired();
  if (cupSet() && kind=="search-error") return failAnswer("queue",f);
  if (kind=="search-error") { V a=f; a.object.emplace_back("error",parse(json::quote(str(f,"message")))); return fail(words(a),nullptr,str(a,"code")); }
  if (active_.omc1()) return meshFrame(f,kind);
  if (kind=="msg") { if (str(f,"from")==peer_) if (const auto* d=f.get("d")) peer(*d); return; }
  if (kind=="welcome") {
    const auto* room=f.get("room"); const auto* relay=room && room->type==V::Type::Object?room->get("omc"):nullptr;
    roomCarries_=relay && relay->type==V::Type::Object;
  }
  if (f.get("players")) {
    if (kind=="welcome") me_=str(f,"me");
    const auto previous=returning?peer_:std::string{};
    players(f);
    // Repeat messages lost during a drop only after confirming the same peer.
    if (returning && phase_=="room" && !peer_.empty() && peer_==previous) {
      if (player_==1) peerSend("want"); else if (!secret_.empty()) sendCode();
      if (!myLink_.empty()) peerSend("link",myLink_);
    }
  }
}
void Match::players(const V& f) {
  if (phase_!="room" || me_.empty()) return;
  std::string peerId,peerName; const auto* ps=f.get("players");
  if (ps) for (const auto& p:ps->array) { auto id=str(p,"id"); if (!id.empty() && id!=me_ && peerId.empty()) { peerId=id; peerName=str(p,"name"); } }
  peerName_=peerName; // the room's name for the opponent: the matched status's "opponent" ("" when the room names none)
  if (!peerId.empty() && peerId!=peer_) { std::lock_guard lock(snapshot_); roomLeft_.clear(); }
  if (peerId==peer_) return;
  if (!peerId.empty()) { stopPreparing(true); preparingSince_=0; }
  // A new opponent gets a new session: never reuse the secret agreed with the last one.
  peer_=peerId; wipe(secret_); ready_=false;
  if (rr_) omc_rr_peer(rr_,peer_.empty()?nullptr:peer_.c_str()); // its capability goes out before our LINK answer
  if (peer_.empty()) {
    if (!room_.empty()) failMatch("Your opponent left.",false,"peer_no");
    else retryDirect(V{});
    return;
  }
  if (room_.empty()) { const auto host=str(f,"host"); player_=(host.empty()?me_<peer_:host==me_)?0:1; }
  openLink();
  if (player_==1) peerSend("want");
  else {
    if (secret_.empty()) { auto s=platform_.random(10); if (s.size()!=10) { wipe(s); peerSend("failed"); return failMatch("The match couldn't start.",true); } secret_=matchHex(s); wipe(s); }
    sendCode();
  }
}
// The app's {"type":"roomPreparing","room","name","percent"} push: an invited friend is downloading or copying the build
// to join this friend room. The room says so and waits: each word counts for 60 s, 15 minutes at most from the first;
// {"done":true} (their game is starting, or they gave up) ends it. After it ends the game's usual wait starts again.
void Match::preparing(const V& p) {
  if (phase_!="room" || !room_.empty() || friendRoom_.empty() || !peer_.empty() || str(p,"room")!=friendRoom_) return;
  if (p.flag("done")==true) { stopPreparing(true); preparingSince_=0; return; }
  const auto now=loop_.now();
  if (!preparingSince_) preparingSince_=now;
  if (now-preparingSince_>=900000) return;
  preparingAt_=now;
  auto name=str(p,"name");
  if (name.size()>40) { name.resize(40); while (!name.empty() && (static_cast<unsigned char>(name.back())&0xC0)==0x80) name.pop_back(); if (!name.empty() && static_cast<unsigned char>(name.back())>=0xC0) name.pop_back(); }
  for (auto& c:name) if (static_cast<unsigned char>(c)<0x20) c=' ';
  if (name.empty()) name="Your friend";
  const auto percent=p.integer("percent",0,100);
  show("room",name+" is getting the game"+(percent?", "+std::to_string(*percent)+"%":"..."));
}
void Match::failAnswer(const std::string& type,const V& a) {
  retryAfter_=ticketDelay(a);
  if (cupSet()) {
    const auto code=str(a,"code");
    if (code=="cup_account" && !guest() && !accountName().empty())
      return fail("This match belongs to another account. You're signed in as "+clean(accountName())+".",nullptr,code);
    // A match can be over in more than one way. The site says which.
    const auto said=code=="cup_over"?sentence(str(a,"error")):std::string{};
    if (const auto* message=cupError(code)) return fail(said.empty()?message:said,nullptr,code);
  }
  fail(refusal(type,a),nullptr,str(a,"code"));
}
std::string Match::refusal(const std::string& type,const V& a) {
  if (str(a,"error").rfind("Unknown request",0)==0) platform_.log("YouGame: this app doesn't know the request \""+type.substr(0,32)+"\"; update YouGame.");
  return words(a);
}
void Match::stopPreparing(bool again) {
  if (!preparingAt_) return;
  preparingAt_=0;
  if (again && phase_=="room") show("room",searchText_);
}
void Match::peer(const V& m) {
  const auto k=str(m,"k"); const auto* field=m.get("v"); const std::string empty;
  const auto& v=field && field->type==V::Type::String?field->string:empty;
  if (k=="link") { if (v=="yes" || v=="no") peerLink_=v; return start(); }
  if (k=="failed" && phase_=="room")
    return failMatch("Your opponent's copy couldn't start the match.",false,"peer_no");
  if (player_==0) {
    if (k=="want" && !secret_.empty()) sendCode();
    else if (k=="got" && !secret_.empty()) { ready_=true; start(); }
  } else if (k=="code" && phase_=="room") {
    // A join code from any copy; a 64-digit hex secret from copies of the first match API.
    auto raw=unhex(v);
    if (raw.size()!=32) { wipe(raw); raw=matchCodeSecret(v); }
    if (raw.size()!=32 && raw.size()!=10) { wipe(raw); return; }
    auto code=matchHex(raw); wipe(raw);
    // A duplicate must never replace a live match's secret.
    if (!secret_.empty() && secret_!=code) { wipe(code); return; }
    wipe(secret_); secret_=code; wipe(code); peerSend("got"); ready_=true; start();
  }
}
void Match::sendCode() {
  auto raw=unhex(secret_); auto code=raw.size()==10?matchJoinCode(raw):secret_; wipe(raw);
  peerSend("code",code); wipe(code);
}
void Match::openLink() {
  closeLink(); myLink_.clear(); peerLink_.clear(); peerSilent_=false; linkClose_.clear(); linkAt_=loop_.now();
  if (!links_ || active_.peerFault==MatchConfig::PeerFault::Drop) return settle(false);
  { std::lock_guard lock(snapshot_); if (!given_.expired()) return; }
  opening_=true;
  const auto run=linkRun_;
  ask("directAttach","{}",[this,run](const V& a){
    if (run!=linkRun_ || !myLink_.empty()) return;
    opening_=false;
    const auto* r=a.get("result");
    if (a.flag("ok")!=true || !r) return settle(false);
    const auto handles=dump(*r);
    if (!channel_ || handles!=channelHandles_) { channel_=channelOpen_(*r); channelHandles_=handles; }
    if (!channel_) return settle(false);
    opening_=true;
    ask("directOpen",Object().num("conn",conn_).str("peer",peer_).text(),[this,run,local=localBroker()](const V& a){
      const auto* result=a.get("result");
      if (run!=linkRun_ || !myLink_.empty()) {
        if (a.flag("ok")==true && result) closeDirect(result->integer("link",1,65535).value_or(0),local);
        return;
      }
      opening_=false; const auto* r=result;
      if (a.flag("ok")!=true || !r) return settle(false);
      const auto id=r->integer("link",1,65535).value_or(0);
      if (!id) return settle(false);
      auto link=std::make_shared<Link>(); link->local=local; link->id=uint16_t(id); link->channel=channel_; link->self=link;
      std::lock_guard lock(snapshot_); current_=std::move(link);
    });
  });
}
void Match::settle(bool up) { myLink_=up?"yes":"no"; peerSend("link",myLink_); start(); }
// The driver needs transport to compare copies. Defer only the start report,
// never the relay packets or capability negotiation.
void Match::roomFrame(const std::string& data) {
  if (comparing_ && data.rfind("{\"t\":\"carrier\"",0)==0) pendingCarrier_=data;
  else send(conn_,data);
}
bool Match::compared(int64_t id,bool compatible) {
  std::lock_guard lock(snapshot_);
  if (id<=0 || id!=comparisonId_ || runningFind_!=requestedFind_ || !handed_ || !current_ || current_->finished) return false;
  comparisonId_=0;
  loop_.post([this,link=current_,compatible]{
    { std::lock_guard lock(snapshot_); if (runningFind_!=requestedFind_ || current_!=link) return; }
    if (comparing_) comparisonResult(compatible);
  });
  return true;
}
void Match::mismatch() {
  fail("Your opponent's game is a different version.",nullptr,"build_mismatch");
}
void Match::comparisonResult(bool compatible) {
  comparing_=false;
  if (compatible) {
    if (!pendingCarrier_.empty()) send(conn_,std::exchange(pendingCarrier_,{}));
    return;
  }
  if (!retryDiffers_ || mode_!="queue" || !held_ || !proposal(proposal_) ||
      receiptSeen_ || loop_.now()-goAt_>=comparisonLimit) return mismatch();
  send(held_,Object().str("type","didnt-start").str("proposal",proposal_).str("reason","differs").text());
  ++generation_;
  endRoom();
  awaitingRetry_=true;
  show("waiting","Your opponent's game is a different version. Waiting for the queue...");
}
void Match::start() {
  if (phase_!="room" || !ready_ || myLink_.empty() || peerLink_.empty() || seatRequest_) return;
  comparing_=!cupSet() && !active_.omc1() && active_.selected.players==2 &&
             parse(target_).flag("compare_before_play")==true;
  const bool mine=current_ && myLink_=="yes";
  if (!mine || peerLink_!="yes") {
    // No direct link on one side or both: the room carries the match when both copies and the room can.
    omc_link relay{};
    const int theirs=peerSilent_?OMC_RR_SILENT:peerLink_=="yes"?OMC_RR_YES:OMC_RR_NO;
    if (active_.peerFault==MatchConfig::PeerFault::Drop || !rr_ ||
        omc_rr_start(rr_,mine?OMC_RR_YES:OMC_RR_NO,theirs,linkClose_.empty()?nullptr:linkClose_.c_str(),&relay)!=1) {
      if (const char* why=rr_?omc_rr_fail_reason(rr_):nullptr) platform_.log(std::string("YouGame: the match didn't start (")+why+").");
      return failMatch("YouGame couldn't connect you to your opponent. Please try again.",myLink_=="no");
    }
    closeLink(); // a half-working direct link of ours is done with
    auto link=std::make_shared<Link>(); link->channel=std::make_shared<RelayChannel>(relay); link->relay=true; link->self=link;
    std::lock_guard lock(snapshot_); current_=std::move(link);
  } else {
    if (rr_) omc_rr_start(rr_,OMC_RR_YES,OMC_RR_YES,nullptr,nullptr); // the room's carrier report: direct
    // libomc reports only to a room that relays. The room wants to hear of a direct link either way.
    if (!roomCarries_ && conn_) roomFrame(Object().str("t","carrier").str("c","direct").text());
  }
  auto bytes=ticketBytes();
  resultKey_=sessionSeed_.size()==32?OmcSession(sessionSeed_).publicKey():std::string{};
  wipe(sessionSeed_); wipe(identity_); wipe(secret_);
  // Keep findSeed_ until cancel() ends this Find. An unclaimed launch can still requeue.
  before_.clear(); // receipts already waiting don't prove this match started
  if (!config_.dataDir.empty()) for (auto& f:platform_.listFiles(utf8(utf8Path(config_.dataDir)/"Receipts"),".receipt")) before_.insert(std::move(f));
  // Publish phase, ticket and link handoff together: the frame thread can call link immediately.
  std::lock_guard lock(snapshot_);
  if (runningFind_!=requestedFind_) { wipe(bytes); return; }
  current_->silent=active_.peerFault==MatchConfig::PeerFault::Silent;
  static std::atomic<int64_t> nextComparison{0};
  if (comparing_) comparisonId_=++nextComparison;
  shownPhase_=phase_="matched"; opponent_=peerName_; text_="Match ready."; ++shown_;
  matchedRoomIdentity_=codeRoom()?(guest()?"guest":withoutApp_?"library":"app"):""; matchedAccount_=str(ticket_,"account");
  status_=matchedStatus();
  wipe(output_); output_=bytes; wipe(bytes); handed_=false; failed_=false; taken_=false;
}
// The only serializer of a driver's launch variables. No transport addresses with a YouGame link.
std::string Match::matchEquiv(const V* go) const {
  // A queue go is authoritative, even when it names no group. A friend
  // room can supply the group on its own go or on the original ticket.
  if (framed_) return equiv_;
  const auto* eq=go?go->get("equiv"):nullptr;
  return equivTags(eq?eq:ticket_.get("equiv"),lower(active_.fingerprint));
}
std::string Match::ticketBytes() const {
  std::string out;
  out.reserve(1700+secret_.size()+identity_.size()+voucher_.size()+active_.fingerprint.size()+playerName_.size()+room_.size()+friendRoom_.size()+str(ticket_,"queue").size());
  const auto put=[&](const char* k,const std::string& v){ auto s=clean(v); out+=k; out+='='; out+=s; out+='\n'; wipe(s); };
  put("OMC_SECRET",secret_); put("OMC_MACHINE",std::to_string(player_));
  // Site-supplied fields are capped so a ticket always fits a version-2 event (8 KB).
  put("OMC_TICKET_ID",capped(room_.empty()?friendRoom_:room_,256));
  // Guest POSTs return a random queue id. The signed-in host gets the ticket's
  // queue name instead, and the driver's default mode must agree on both ends.
  put("OMC_MODE",codeRoom()?"private":capped(str(ticket_,"queue").empty()?mode_:str(ticket_,"queue"),256));
  put("OMC_SEATS",std::to_string(active_.seats));
  if (unhex(active_.fingerprint).size()==32) put("OMC_FINGERPRINT",lower(active_.fingerprint)); // the same case as OMC_EQUIV's tags
  if (active_.engineRelease) put("OMC_ENGINE_RELEASE",*active_.engineRelease);
  // Only when the site signed a group for these two builds: a go frame's, else the ticket result's.
  // A queue frame's say is final (none = same build); the ticket result's group is only for a room
  // no frame named (a friend's room), where the site knew both players when it issued the ticket.
  if (unhex(active_.fingerprint).size()==32)
    if (const auto eq=matchEquiv(); !eq.empty()) put("OMC_EQUIV",eq);
  // libomc 73e16d0+: an OMC_ line it can't keep refuses the whole ticket, so send only what's valid.
  if (identity_.size()==272) {
    put("OMC_IDENTITY",identity_);
    if (!signedTicket_.empty()) put("OMC_SIGNED_TICKET",matchHex(signedTicket_));
    // The site's voucher for seat 0 (up to 1024 bytes); the driver reads it only beside an identity.
    if (!voucher_.empty() && voucher_.size()<=2048 && !unhex(voucher_).empty()) put("OMC_VOUCHER",voucher_);
  }
  // Read only this Find's target and seat. A guest never inherits a cached account name.
  auto name=guest()?guestName(str(parse(target_),"player_name")):capped(accountName(),256);
  if (guest() && name.empty()) {
    if (const auto* player=ticket_.get("player")) name=guestName(str(*player,"name"));
  }
  put("OMC_PLAYER_NAME",name.empty()?"Player":name);
  return out;
}
void Match::closeConn(int64_t& c) { closeSocket(std::exchange(c,0),localBroker()); }
void Match::closeSocket(int64_t id,bool local,bool rejoin) {
  if (id) ask("netClose",Object().num("conn",id).num("code",1000).str("reason",rejoin?"rejoin":"left").text(),{},30000,local?Broker::Local:Broker::App);
}
void Match::closeHeld() { proposal_.clear(); closeConn(held_); }
void Match::closeLink() {
  ++linkRun_; opening_=false;
  std::shared_ptr<Link> old;
  { std::lock_guard lock(snapshot_); old=std::move(current_); }
  if (old && !old->relay) closeDirect(old->id,old->local);
}
// Only this client owns directOpen's ids. Its request goes to the same broker, even on a
// late answer after cancel. The game gets an opaque omc_link, never a second close to send.
void Match::closeDirect(int64_t id,bool local) {
  if (id) ask("directClose",Object().num("link",id).text(),{},30000,local?Broker::Local:Broker::App);
}
// Both next() and the separate v1 link() claim the placement. A v1
// caller still needs its ticket between link() and take_match().
bool Match::withdrawPlacement() {
  std::lock_guard lock(snapshot_);
  if (handed_) return false;
  if (readyMesh_) {
    readyMesh_.reset();
    handed_=true;
    return true;
  }
  if (output_.empty() || signedTicket_.empty()) return false;
  signedTicket_.clear(); wipe(output_); handed_=true;
  return true;
}
bool Match::cupTicket(const V& result) {
  const auto* cup=result.get("cup");
  if (result.str("mode")!="cup" || !cup || !str(result,"room").empty() ||
      (accountSet() && (str(result,"url").empty() || result.str("queue")!="casual" ||
                        !result.get("player") || str(*result.get("player"),"id").empty()))) return false;
  const auto match=str(*cup,"match"), opponent=str(*cup,"opponent");
  const auto best=cup->integer("bestOf",3,5), until=cup->integer("until",1,9007199254740991LL);
  if (match.empty() || match.size()>128 || opponent.empty() || opponent.size()>256 ||
      !until || (best!=3 && best!=5) || (cup_ && (cup_->match!=match || cup_->bestOf!=*best))) return false;
  searchText_="Waiting for "+clean(opponent);
  const auto waiting=Object().str("match",match).num("bestOf",*best).str("opponent",opponent).num("until",*until).text();
  std::lock_guard lock(snapshot_);
  cup_=Cup{match,waiting,int(*best),{},waiting};
  return true;
}
bool Match::beginSet(const V& go) {
  const auto& info=*go.get("set");
  const auto id=str(info,"id");
  const auto best=info.integer("bestOf",1,255), wins=info.integer("winsRequired",1,128);
  const auto expires=info.integer("expires",1,9007199254740991LL);
  if (active_.omc1() || findSeed_.size()!=32 || id.empty() || id.size()>64 ||
      id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos ||
      !best || !expires || (best!=3 && !(cupSet() && best==5)) || wins!=*best/2+1) return false;
  std::vector<int> prior;
  std::string progress;
  if (cupSet()) {
    const auto* cup=go.get("cup");
    if (!cup_ || !cup || cup->str("match")!=cup_->match || best!=cup_->bestOf ||
        !go.integer("slot",0,1) || (go.get("mode") && go.str("mode")!="cup")) return false;
    const auto* games=cup->get("games");
    const auto* names=cup->get("names");
    if (!games || games->type!=V::Type::Array || games->array.size()>=size_t(*best) ||
        !names || names->type!=V::Type::Array || names->array.size()!=2) return false;
    for (const auto& name:names->array)
      if (name.type!=V::Type::String || name.string.empty() || name.string.size()>256) return false;
    int score[2]={};
    for (const auto& slot:games->array) {
      if (slot.type!=V::Type::Number || (slot.number!=0 && slot.number!=1) || ++score[int(slot.number)]>=*wins)
        return false;
      prior.push_back(int(slot.number));
    }
    auto view=Object().str("match",cup_->match).raw("names",dump(*names)).raw("games",dump(*games));
    if (auto live=cup->str("live")) view.str("live",*live);
    if (auto now=go.integer("now",1,9007199254740991LL)) view.num("now",*now);
    progress=view.text();
  }
  const auto data=Object().str("id",id).num("bestOf",*best).num("winsRequired",*wins).num("expires",*expires);
  std::lock_guard lock(snapshot_);
  if (cup_) { cup_->prior=std::move(prior); cup_->status=std::move(progress); }
  set_=Set{id,data.text(),{},int(*best),int(*wins),loop_.now()+setWait};
  setResult_.clear();
  return true;
}
int Match::setReport(const char* id,const int* games,size_t count) {
  std::lock_guard lock(snapshot_);
  if (!id || !games || !set_ || set_->id!=id || runningFind_!=requestedFind_ || set_->abort ||
      count<size_t(set_->wins) || count>size_t(set_->bestOf)) return 0;
  if (cup_ && (count<=cup_->prior.size() || !std::equal(cup_->prior.begin(),cup_->prior.end(),games))) return 0;
  int wins[2]={};
  std::string list="[";
  for (size_t i=0;i<count;++i) {
    const int slot=games[i];
    if ((slot!=0 && slot!=1) || (++wins[slot]==set_->wins)!=(i+1==count)) return 0;
    if (i) list+=',';
    list+=char('0'+slot);
  }
  list+=']';
  if (!set_->games.empty()) return list==set_->games;
  if (set_->final && !set_->organizer) return 0;
  set_->games=std::move(list);
  return 1;
}
int Match::setAbort(const char* id) {
  std::lock_guard lock(snapshot_);
  if (!id || !set_ || set_->id!=id || runningFind_!=requestedFind_ || !set_->games.empty() || set_->final) return 0;
  set_->abort=true;
  return 1;
}
// Return true while a report needs a verdict. Only a welcome admits us to
// the room, including after a rejoin. A pending verdict still needs replay.
bool Match::flushSet(bool leaving) {
  if (!set_) return false;
  bool decided=false;
  std::string id,games;
  {
    std::lock_guard lock(snapshot_);
    if (loop_.now()>=set_->until) {
      if (!set_->final && (cup_ || (set_->gone && !set_->abort))) {
        set_->lost=true;
        setResult_.clear(); // a "pending" that nothing can follow
      }
      set_->final=true; set_->organizer=false;
    }
    // Rooms still keeps a finished report for the organizer. It goes out once and needs no verdict.
    if (set_->final && (!set_->organizer || set_->sent || set_->games.empty())) return false;
    if (leaving && !cup_ && set_->games.empty()) set_->abort=true;
    if (set_->sent || !conn_ || droppedAt_ || !setWelcomed_ || (!set_->abort && set_->games.empty()))
      return !set_->games.empty();
    set_->sent=true;
    id=set_->id; games=set_->games;
    decided=set_->final;
  }
  send(conn_,setFrame(id,games));
  return !decided && !games.empty();
}
std::string Match::setFrame(const std::string& id,const std::string& games) const {
  auto frame=Object().str("t",games.empty()?"set-abort":"set-report").str("id",id);
  if (!games.empty()) {
    const auto sig=OmcSession(findSeed_).sign(omcSetBytes(id,games));
    frame.raw("games",games).str("sig",omcBase64(sig));
  }
  return frame.text();
}
void Match::retireBroker() {
  // The old local host ends with the route. A game-owned relay can survive it.
  for (const auto& d:deliveries_) if (d->route==Broker::App) closeSocket(d->conn,false);
  deliveries_.clear();
}
void Match::detachSet() {
  auto d=std::make_shared<SetDelivery>();
  d->id=set_->id; d->room=room_; d->ticket=str(ticket_,"ticket");
  d->route=localBroker()?Broker::Local:Broker::App;
  d->giveUpAt=set_->until; d->goneAt=set_->goneAt;
  d->frame=setFrame(d->id,set_->games);
  d->accepted=set_->accepted; d->cup=cup_.has_value(); d->organizer=set_->organizer;
  d->guest=guest(); d->kept=set_->kept;
  // Find may arrive between a foreground rejoin request and its answer.
  // Transfer that open too, before cancel invalidates its callback.
  if (!conn_ && droppedAt_) for (auto& entry:pending_) {
    auto& request=entry.second;
    if (request.type!="netOpen" || request.always || request.generation!=generation_) continue;
    request.always=d->opening=true;
    request.done=[this,d](const V& a){deliveryOpened(d,a);};
    break;
  }
  // Rotate one local socket between previous sets. The app always sends
  // leave on netClose, so keep its socket until Rooms accepts the report.
  if (d->route==Broker::App || std::none_of(deliveries_.begin(),deliveries_.end(),[](const auto& p){
    return p->opening || p->conn;
  })) {
    d->conn=std::exchange(conn_,0);
    d->sent=d->conn && !droppedAt_ && set_->sent;
    d->until=loop_.now()+(d->sent?20000:5000);
    d->pingAt=loop_.now()+5000;
  } else closeSocket(std::exchange(conn_,0),true,true);
  deliveries_.push_back(std::move(d));
  over(true);
}

bool Match::setGone(const V& close,int64_t& since,bool kept) const {
  const auto status=close.integer("refused",400,599).value_or(0);
  if (status!=401 && status!=404) return false;
  // No fresh ticket can follow once the sign-in ended, so a refused one is final.
  if (kept && status==401) return true;
  if (!since) since=loop_.now();
  return loop_.now()-since>=10000;
}
std::vector<Rooms::Seat> Match::sets() const {
  std::vector<Rooms::Seat> out;
  for (const auto& d:deliveries_) if (!d->done && !d->guest) out.push_back({d->ticket,d->room});
  if (set_ && !guest() && !room_.empty() && loop_.now()<set_->until) out.push_back({str(ticket_,"ticket"),room_});
  return out;
}
// Nothing can bring this report to its room any more. Say so unless the player has started something else.
void Match::deliveryLost(SetDelivery& d) {
  if (d.done) return;
  d.done=true;
  if (d.organizer) return;
  platform_.log("YouGame: a set's room is gone; its report couldn't be delivered");
  {
    std::lock_guard lock(snapshot_);
    if (phase_!="idle" || failed_ || d.left!=requestedFind_) return;
    setResult_.clear();
  }
  const char* text=d.cup?CUP_GONE:SET_GONE;
  show("idle",text,text,d.cup?"cup_over":"set_lost");
}
void Match::pumpDeliveries() {
  if (deliveries_.empty()) return;
  const auto now=loop_.now();
  std::shared_ptr<SetDelivery> next;
  bool busy=false;
  for (auto it=deliveries_.begin();it!=deliveries_.end();) {
    auto& d=**it;
    if (d.done || now>=d.giveUpAt || (d.organizer && d.conn && d.sent && now>=d.until)) {
      d.done=true;
      closeSocket(d.conn,d.route==Broker::Local);
      it=deliveries_.erase(it);
      continue;
    }
    if (d.conn && now>=d.until && (!d.sent || deliveries_.size()>1) &&
        (d.route==Broker::Local || d.accepted)) {
      closeSocket(std::exchange(d.conn,0),d.route==Broker::Local,true);
      d.retryAt=now+d.delay;
      d.delay=std::min(60000,d.delay*2);
    }
    if (d.conn && d.sent && now>=d.pingAt) {
      d.pingAt=now+5000;
      ask("netSend",Object().num("conn",d.conn).str("data",R"({"t":"ping","at":0})").text(),{},30000,d.route);
    }
    if (d.conn || d.opening) busy=true;
    else if (now>=d.retryAt && (!next || d.retryAt<next->retryAt)) next=*it;
    ++it;
  }
  if (busy || !next) return;
  next->opening=true; next->sent=false;
  ask("netOpen",Object().str("ticket",next->ticket).str("room",next->room).text(),[this,next](const V& a){
    deliveryOpened(next,a);
  },5000,next->route);
}
void Match::deliveryOpened(const std::shared_ptr<SetDelivery>& next,const V& a) {
  next->opening=false;
  const auto* r=a.get("result");
  const auto c=r && a.flag("ok")==true ? r->integer("conn",1,9007199254740991LL).value_or(0) : 0;
  if (!next->done && std::find(deliveries_.begin(),deliveries_.end(),next)==deliveries_.end()) {
    if (next->route==Broker::App) closeSocket(c,false);
    return;
  }
  if (next->done || loop_.now()>=next->giveUpAt) return closeSocket(c,next->route==Broker::Local);
  next->conn=c;
  next->until=loop_.now()+5000;
  if (!c && str(a,"code")=="no_ticket") return deliveryLost(*next);
  if (!c) {
    next->retryAt=loop_.now()+next->delay;
    next->delay=std::min(60000,next->delay*2);
  }
}

bool Match::deliveryEvent(const V& push,Broker source) {
  const auto c=push.integer("conn",1,9007199254740991LL);
  if (!c) return false;
  for (auto& item:deliveries_) {
    auto& d=*item;
    if (d.conn!=*c || (source!=Broker::Current && source!=d.route)) continue;
    if (push.str("event")=="close") {
      d.conn=0;
      if (d.organizer && d.sent) d.done=true;
      else if (setGone(push,d.goneAt,d.kept)) deliveryLost(d);
      d.retryAt=loop_.now()+d.delay;
      d.delay=std::min(60000,d.delay*2);
    } else if (push.str("event")=="message" && !d.done) {
      const auto f=parse(str(push,"data"));
      const auto kind=f.str("t").value_or(str(f,"type"));
      if (kind=="welcome") { d.giveUpAt=loop_.now()+setWait; d.goneAt=0; }
      if (kind=="welcome" && !d.sent) {
        d.sent=true;
        d.until=loop_.now()+(d.organizer?5000:20000); d.pingAt=loop_.now()+5000;
        ask("netSend",Object().num("conn",d.conn).str("data",d.frame).text(),{},30000,d.route);
      } else if (kind=="set-result" && f.str("id")==d.id && f.str("status")=="pending") {
        d.accepted=true;
      } else if (kind=="set-result" && f.str("id")==d.id &&
                 (f.str("status")=="confirmed" || f.str("status")== (d.cup?"organizer":"void"))) {
        // The organizer decides, but a report that hasn't gone out on this socket still goes to them.
        if (f.str("status")=="organizer" && !d.sent) d.organizer=true;
        else d.done=true; // Only the delivery pump closes this socket.
      }
    }
    return true;
  }
  return false;
}
void Match::setResult(const V& f) {
  const auto status=str(f,"status");
  if (!set_ || set_->final || str(f,"id")!=set_->id ||
      (status!="pending" && status!=(cup_?"organizer":"void") && status!="confirmed")) return;
  auto out=Object().str("id",set_->id).str("status",status);
  if (status=="organizer") {
    if (auto left=f.integer("left",0,1)) out.num("left",*left);
    out.str("why",statusCode(str(f,"why")));
  }
  if (auto winner=f.integer("winner",0,1)) out.num("winner",*winner);
  if (const auto* games=f.get("games")) {
    if (games->type!=V::Type::Array || games->array.size()>size_t(set_->bestOf)) return;
    for (const auto& slot:games->array)
      if (slot.type!=V::Type::Number || (slot.number!=0 && slot.number!=1)) return;
    out.raw("games",dump(*games));
  }
  std::lock_guard lock(snapshot_);
  if (runningFind_==requestedFind_) setResult_=out.text();
  set_->accepted=true;
  set_->final=status!="pending"; set_->organizer=status=="organizer";
}
// Its game may still be running on its own link, so this counts when that ends. A newer Find or Cancel says its own.
bool Match::matchLost() const {
  std::lock_guard lock(snapshot_);
  return set_ && set_->lost && runningFind_==requestedFind_;
}
void Match::leave(bool cancelSearch,uint64_t request) {
  // A posted Cancel may precede another Find. It must never claim that Find's id.
  if (request && request<=runningFind_) return;
  if (flushSet(true) && cancelSearch) {
    detachSet();
    std::lock_guard lock(snapshot_);
    deliveries_.back()->left=request?request:runningFind_;
  }
  else if (!cancelSearch) return over();
  else cancel();
  if (request) { std::lock_guard lock(snapshot_); runningFind_=request; }
}
void Match::endRoom() {
  comparing_=awaitingRetry_=false; pendingCarrier_.clear();
  if (!resultKey_.empty()) lastResultKey_=resultKey_;
  focusUntil_=0; codeSeat_.reset();
  signedTicket_.clear(); resultKey_.clear(); waitingProposal_.reset();
  if (seatRequest_) pending_.erase(std::exchange(seatRequest_,0));
  meshEnd();
  if (rr_) omc_rr_end(rr_); // a relayed match's link stops; its totals are logged
  if (conn_) send(conn_,phase_=="queue"?"{\"t\":\"cancel\"}":"{\"t\":\"leave\"}");
  closeLink(); closeConn(conn_); room_.clear(); friendRoom_.clear(); equiv_.clear(); framed_=false; me_.clear(); peer_.clear(); peerName_.clear();
  wipe(secret_); wipe(sessionSeed_); wipe(identity_); myLink_.clear(); peerLink_.clear(); peerSilent_=false; linkClose_.clear();
  player_=-1; ready_=false; droppedAt_=rejoinAt_=0; rejoinDelay_=0; preparingAt_=preparingSince_=0;
  busyRetries_=busySeconds_=0; busyAt_=0; roomGone_=roomClosed_=false; rematchTries_=-1;
  std::lock_guard lock(snapshot_); clearSnapshot(false); openRoom_.clear();
  set_.reset(); cup_.reset(); welcomeUntil_=0; setWelcomed_=finishingSet_=false;
  interrupted_.reset();
  roomLobby_=false; lobbyStatus_.clear(); roomError_.clear(); pairStatus_.clear();
  creatingRoom_=false; roomStatus_.clear(); openAlias_.clear(); waitUntil_=0; directUntil_=0; directRetries_=0; codeSearch_=false;
}
void Match::cancel() {
  // Invalidate callbacks first, including a late netOpen/directOpen (line closes their resources).
  ++generation_;
  endRoom(); closeHeld(); finding_=signing_=requeue_=paused_=false; resumeUntil_=0; accepted_.clear();
  localSeats_.clear(); guestSkew_=0; receiptSeen_=false; voucher_.clear(); ticket_=V{}; wipe(request_); wipe(findSeed_);
  localAccount_=automatic_=allowGuest_=active_.guest=false;
  queueReconnects_=0; retryDiffers_=false;
  accountRetry_=0;
  // A consumer can cancel after FAILED before reading status(). Keep the reason until Find.
  { std::lock_guard lock(snapshot_); if (failed_) { phase_="idle"; return; } }
  show("idle","");
}
void Match::hold(bool paused) {
  if (mode_!="queue" || cupSet() || phase_=="idle" || paused_==paused) return;
  paused_=paused;
  if (paused) waitingProposal_.reset();
  if (phase_=="queue" && conn_) send(conn_,Object().str("type",paused? "pause":"resume").text());
}
void Match::over(bool closing) {
  if (!closing && awaitingRetry_) return;
  if (!closing && roomLobby_ && phase_=="room" && droppedAt_) return;
  if (!closing && hosted_ && (hosted_->reportUntil || (roomLobby_ && !hosted_->committed))) return;
  // File-based drivers already left durable receipts. Never enumerate a
  // potentially unbounded directory on close. The next idle sweep logs them.
  if (!closing && phase_=="matched" && !finishingSet_) sweepReceipts(true);
  if (flushSet() && !closing) {
    // Link release can come while the room is offline. Keep pumping
    // rejoin and replay even after a pending answer.
    finishingSet_=true;
    return;
  }
  if (!closing && hosted_ && hosted_->committed) {
    if (!hosted_->reportUntil) hostedReport({},"drop");
    return; // Leaving before the other reports arrive would void a completed game.
  }
  if (onOver) onOver();
  // libomc has no session-connected callback in this table. A receipt proves this was a match;
  // a driver releasing its link without one may have failed before its first checkpoint.
  if (!closing && !set_ && phase_=="matched" && !receiptSeen_ && held_ && proposal(proposal_) && loop_.now()-goAt_<90000)
    send(held_,Object().str("type","didnt-start").str("proposal",proposal_).text());
  const auto played=phase_=="matched" && codeRoom() && !roomClosed_?roomLower(friendRoom_):std::string{};
  lastCodeSeat_=played.empty()?std::nullopt:codeSeat_;
  if (matchLost()) return cup_?fail(CUP_GONE,nullptr,"cup_over"):fail(SET_GONE,nullptr,"set_lost");
  cancel();
  lastRoom_=played; lastRoomAt_=loop_.now();
}
// Report before endRoom clears the link answers. A game may never see a failed status:
// an automatic retry can go straight from room to queue between two polls.
void Match::tellMatchFailed(const std::string& text,const char* reason) {
  if (!reason) {
    if (myLink_=="no") reason="link_no";
    else if (peerSilent_) reason="peer_silent";
    else if (peerLink_=="no") reason="peer_no";
    else if (!myLink_.empty() && peerLink_.empty()) reason="peer_silent";
    else reason="other";
  }
  auto body=Object().str("room",room_.empty()?friendRoom_:room_).flag("queued",!room_.empty())
                    .str("reason",reason).str("text",capped(text,199));
  if (!linkClose_.empty()) body.str("link",linkClose_);
  ask("matchFailed",body.text());
}
void Match::fail(const std::string& text,const char* reason,std::string code) {
  if (phase_=="room" || signing_) tellMatchFailed(text,signing_?"signin":reason);
  cancel(); show("idle",text,text,code); retryAfter_=0;
}
bool Match::retryDirect(const V& event) {
  if (!directUntil_ || (phase_!="room" && phase_!="waiting") || roomGone_) return false;
  // The frame and close describe the same abandoned room. Retire its
  // connection before retrying the original codes with a fresh Find key.
  const auto deadline=directUntil_;
  const int attempt=directRetries_+1;
  const bool coded=codeSearch_;
  auto seat=codeSeat_; // the search goes on as the same player
  ++generation_;
  endRoom();
  codeSearch_=coded; codeSeat_=std::move(seat);
  directUntil_=waitUntil_=deadline;
  directRetries_=attempt;
  // Admission replaced the typed codes with a long room id for rejoin.
  // Only an explicit Direct retry goes back to the original search.
  auto req=parse(request_);
  const auto options=parse(target_);
  req.object.erase(std::remove_if(req.object.begin(),req.object.end(),[](auto& field){
    if (field.first=="omc_seed") wipe(field.second.string);
    return field.first=="omc_seed" || field.first=="omc_session" || field.first=="room" ||
           field.first=="direct" || field.first=="connect_code" || field.first=="opponent_game";
  }),req.object.end());
  req.object.emplace_back("direct",parse(json::quote(directTo_)));
  if (options.get("connect_code")) req.object.emplace_back("connect_code",parse(json::quote(upperCode(str(options,"connect_code")))));
  if (options.get("opponent_game")) req.object.emplace_back("opponent_game",parse(json::quote(str(options,"opponent_game"))));
  wipe(request_); request_=dump(req);
  if (accountDirect()) directRequest();
  localSeats_.clear(); voucher_.clear(); ticket_=V{};
  if (guest()) {
    findKey();
    if (findSeed_.empty()) { fail("Couldn't make the match's signing key."); return true; }
  }
  const auto random=platform_.random(1);
  const int jitter=random.empty()?0:uint8_t(random[0]);
  int64_t delay=(attempt==1?1500:attempt==2?3000:5000)+jitter;
  for (const auto* field:{"retryAfter","retry_after"})
    delay=std::max<int64_t>(delay,1000*event.integer(field,1,86400).value_or(0));
  busyAt_=loop_.now()+delay;
  platform_.log("Direct: asking again ("+std::to_string(attempt)+")");
  show("waiting",searchText_);
  return true;
}
void Match::searchExpired() {
  // The old socket can send both search-error and close 4004. Retire
  // its id before either event can start a second retry. Keep the Find.
  ++generation_;
  closeConn(conn_);
  accepted_.clear(); waitingProposal_.reset(); resumeUntil_=0;
  busyAt_=loop_.now()+5000;
  show("queue",searchText_);
}
void Match::reconnectQueue(bool silent) {
  // A transport loss is not a cancellation. Retire the id before a late close or go.
  closeConn(conn_);
  waitingProposal_.reset();
  if (queueReconnects_>=2)
    return fail("Lost the connection to the queue. Search again.",nullptr,"unreachable");
  ++queueReconnects_;
  if (!accepted_.empty() && !resumeUntil_) resumeUntil_=loop_.now()+60000;
  show("queue","Reconnecting to the queue...");
  // Keep the original ticket and seat while they are fresh. For an old ticket
  // use the same renewal path as an unexpected close, still on this Find.
  if (silent && loop_.now()-ticketAt_<180000) return connect("");
  ticket();
}
void Match::searchAgain() { show("queue","Couldn't reach the other player. Searching again..."); ticket(); }
void Match::failMatch(const std::string& message,bool ours,const char* reason) {
  if (active_.omc1() && mesh_ && mode_!="queue") return meshAbort(false);
  if (room_.empty() || cupSet()) return fail(message,reason);
  tellMatchFailed(message,reason);
  const bool tell=ours && held_ && proposal(proposal_) && loop_.now()-goAt_<90000;
  if (tell) send(held_,Object().str("type","didnt-start").str("proposal",proposal_).text());
  endRoom(); ++generation_;
  show("queue",message+" Searching again...");
  if (tell) { requeue_=true; requeueAt_=loop_.now(); }
  else { closeHeld(); searchAgain(); }
}
void Match::rejoin() {
  { std::lock_guard lock(snapshot_); roomOpen_=false; }
  // Try on the next tick, then back off while the direct link keeps its 20 s grace.
  const auto now=loop_.now();
  if (!droppedAt_) droppedAt_=now;
  rejoinAt_=now+rejoinDelay_;
  rejoinDelay_=rejoinDelay_?std::min(2000,rejoinDelay_*2):250;
}
void Match::disconnected(Broker source) {
  // A private app client can close during a Find owned entirely by the in-process host.
  if (localBroker() && source==Broker::App) return;
  forgetPlayer();
  broker_=links_=false; channel_.reset();
  if (phase_!="idle") fail("YouGame closed.",nullptr,"app_closed");
}
// A driver that writes its receipts to files (libomc's driver without host.receipt) needs no game
// code: upload each one while no match is starting, and delete it once YouGame has it.
void Match::sweepReceipts(bool ending) {
  if (config_.dataDir.empty() || !broker_) return; // first sweep as soon as YouGame answers
  sweepAt_=loop_.now();
  for (const auto& path:platform_.listFiles(utf8(utf8Path(config_.dataDir)/"Receipts"),".receipt")) {
    if (sending_.count(path) || refused_[path]>=3) continue;
    if (auto it=retryAt_.find(path); it!=retryAt_.end()) {
      if (it->second>loop_.now()) continue;
      retryAt_.erase(it);
    }
    auto bytes=platform_.readFile(path,32768);
    if (bytes.empty()) continue;
    const bool ended=ending && !before_.count(path) &&
        (hosted_?hostedReceipt(bytes):active_.omc1() || currentReceipt(bytes));
    if (ended) {
      receiptSeen_=true; closeHeld(); // this match left a receipt: it started
      if (withoutApp_ && onResult) onResult(bytes);
    }
    sending_.insert(path);
    // ended: the match that just finished (its replay goes with it), never a leftover from an earlier run.
    auto o=Object().str("receipt",matchHex(bytes)).flag("file",true); if (ended) o.flag("ended",true);
    ask("matchReceipt",o.text(),[this,path,digest=sha256Hex(bytes,{})](const V& a){
      sending_.erase(path);
      if (a.flag("ok")==true) {
        if (sha256Hex(platform_.readFile(path,32768),{})==digest) platform_.removeFile(path);
        refused_.erase(path); platform_.log("YouGame: match result uploaded.");
      }
      else if (const auto seconds=a.integer("retryAfter",1,INT32_MAX)) retryAt_[path]=loop_.now()+1000LL * *seconds;
      else if (str(a,"code")!="noAnswer" && str(a,"code")!="queued") { ++refused_[path]; platform_.log("YouGame: signed result upload was not accepted."); }
    });
  }
}
void Match::receipt(const std::string& bytes) {
  if (active_.omc1() && (!mesh_ || phase_!="matched")) return; // stale callback after void_all
  if (bytes.empty() || bytes.size()>32768) return;
  if (hosted_ && !hostedReceipt(bytes)) return;
  // A late result still belongs in the upload queue. Only the matching
  // link can lose its recovery socket or have a replay attached.
  const bool ended=phase_!="matched" || active_.omc1() || currentReceipt(bytes);
  if (ended && withoutApp_ && onResult) onResult(bytes);
  if (ended && phase_=="matched") { receiptSeen_=true; closeHeld(); }
  auto request=Object().str("receipt",matchHex(bytes));
  if (ended) request.flag("ended",true);
  ask("matchReceipt",request.text(),[this](const V& a){
    platform_.log(a.flag("ok")==true?"YouGame: match result uploaded.":"YouGame: signed result upload was not accepted.");
  });
}
bool Match::line(const std::string& line,Broker source) {
  const auto at=line.find('{'); if (at==std::string::npos) return false;
  const auto v=parse(line.substr(at));
  if (auto id=v.integer("re",0x100000000LL,9007199254740991LL)) {
    const auto it=pending_.find(*id); if (it==pending_.end()) return true;
    auto p=std::move(it->second); pending_.erase(it);
    if (v.flag("ok")==true) if (const auto* r=v.get("result")) {
      if (p.type=="netOpen") connections_.insert(r->integer("conn",1,9007199254740991LL).value_or(0));
      if (p.type=="directOpen") linkIds_.insert(r->integer("link",1,65535).value_or(0));
    }
    // A reset can arrive before the loop retires this generation.
    if (!p.always && (p.generation!=generation_ || !currentFind())) {
      if (v.flag("ok")==true) if (const auto* r=v.get("result")) {
        if (p.type=="netOpen") closeSocket(r->integer("conn",1,9007199254740991LL).value_or(0),p.local);
        if (p.type=="directOpen") closeDirect(r->integer("link",1,65535).value_or(0),p.local);
      }
      return true;
    }
    if (p.done) p.done(v);
    return true;
  }
  const auto* push=v.get("push"); if (!push) return false;
  const auto type=str(*push,"type");
  if (type=="join" && !str(*push,"room").empty()) {
    if (holdInvite(*push)) return false;
    joinedHello_=true;
    // A join push is a new action. Reserve its own id even if a previous Find
    // or Cancel has reset the snapshot but has not run on Loop yet. A hello
    // reply, by contrast, remains part of the search that requested it.
    const auto target=config_.roomTarget(*push);
    if (sameRoom("room",target)) return false;
    const auto request=resetSnapshot(true);
    find("room",target,MatchConfig::read(target,config_),request);
    if (finding_) focusUntil_=loop_.now()+10000;
    return false;
  }
  if (type=="roomPreparing") { preparing(*push); return false; }
  if ((type=="signedOut" || type=="signedIn") && !guest()) forgetPlayer();
  if (type=="signedOut" && source!=Broker::App) {
    if (set_ && !guest()) set_->kept=true;
    for (const auto& d:deliveries_) if (!d->guest) d->kept=true;
  }
  if (type=="signedOut" && withoutApp_ && !guest() && !finding_ && phase_!="idle" && phase_!="matched" &&
      source!=Broker::App) fail("Sign in to YouGame to play online.",nullptr,"signedOut");
  // The app answered hello before its page knew the player, and says who it is now. Never for a Find on this
  // library's own account.
  if (type=="playerArrived" && !guest() && (source!=Broker::App || !localBroker()))
    if (const auto* r=push->get("result")) readPlayer(*r);
  if (type=="signedIn" && signing_) { signing_=false; show("queue",searchText_); hello(); ticket(); }
  if (type=="signInCancelled" && signing_) cancel();
  if (type=="signInCancelled" && signing_) cancel();
  if ((type=="signInFailed" || type=="signInExpired") && signing_) fail("Couldn't sign in. Try again.");
  if (type=="net" && !deliveries_.empty() && deliveryEvent(*push,source)) return true;
  // A close from the other broker may reuse the current connection number.
  if ((type=="net" || type=="direct" || type=="netEnd") && source!=Broker::Current &&
      (source==Broker::Local)!=localBroker()) return false;
  if (type=="netEnd") { disconnected(source); return false; }
  if (type=="direct") {
    const auto id=push->integer("link",1,65535).value_or(0);
    if (mesh_ && str(*push,"event")=="close" && meshClosed(id)) return true;
    if (id && current_ && !current_->relay && current_->id==id) {
      if (str(*push,"event")=="close") {
        linkClose_=str(*push,"code");
        // A pair that can relay settles this in start(), once both LINK answers are in. A link we already called
        // working can't be taken back: that match fails as before.
        const bool relay=rr_ && omc_rr_can_relay(rr_);
        if (phase_=="room" && relay && myLink_.empty()) settle(false);
        else if (phase_=="room" && (!relay || myLink_=="yes"))
          failMatch("The match's link closed.",true,linkClose_=="room_closed"?"room_closed":
                    linkClose_=="peer_left"?"peer_no":linkClose_=="peer_silent"?"peer_silent":"link_no");
        else if (phase_=="matched" && !receiptSeen_ && !comparing_) {
          if (withdrawPlacement()) failMatch("The match's link closed.",true,"link_no");
          else if (!set_ && held_ && proposal(proposal_) && loop_.now()-goAt_<90000) {
            send(held_,Object().str("type","didnt-start").str("proposal",proposal_).text());
            proposal_.clear();
          }
        }
      }
      return true;
    }
    return linkIds_.count(id)!=0;
  }
  if (type!="net") return false;
  const auto c=push->integer("conn",1,9007199254740991LL).value_or(0);
  if (!c || (c!=conn_ && c!=held_)) return connections_.count(c)!=0;
  const auto event=str(*push,"event");
  if (event=="message") {
    const auto data=str(*push,"data");
    if (c==conn_ && rr_ && !active_.omc1()) {
      const int r=omc_rr_frame(rr_,data.data(),data.size());
      if (r==OMC_RR_TAKEN) return true;
      // The other player left a relayed match: its link stops, and the driver ends the match as on a lost peer.
      if (r==OMC_RR_PEER_LEFT) {
        omc_rr_end(rr_);
        if (codeRoom()) frame(parse(data));
        return true;
      }
    }
    frame(parse(data),c==held_);
  }
  else if (event=="open" && c==conn_) {
    pingAt_=loop_.now();
    // A search pings at once and then every 5 s, so rooms knows its pace from the start and leaves a search whose socket
    // died without its close out of proposals (a few seconds offline right after it joined included).
    if (phase_=="queue") {
      queueHeardAt_=pingAt_;
      show("queue",queueReconnects_?searchText_:text_,"","",true);
    }
    if (phase_=="queue" && paused_) send(conn_,Object().str("type","pause").text());
    if (phase_=="queue") send(conn_,Object().str("t","ping").num("at",pingAt_-ticketAt_).text());
  }
  else if (event=="error" && c==conn_) {
    connError_=str(*push,"message");
    if (!str(*push,"code").empty()) connErrorCode_=str(*push,"code");
  }
  else if (event=="close") {
    if (c==held_ && awaitingRetry_) { held_=0; mismatch(); return true; }
    if (c==held_) { held_=0; proposal_.clear(); if (std::exchange(requeue_,false)) searchAgain(); }
    else {
      { std::lock_guard lock(snapshot_); roomOpen_=false; }
      conn_=0; waitingProposal_.reset();
      if (mesh_ && roomLobby_ && hosted_ && hosted_->committed) {
        // A quick replacement can beat the old socket's close at Rooms.
        // Keep the grant identity, never the links or the peer secrets.
        const auto& h=*hosted_;
        interrupted_=Interrupted{friendRoom_,me_,h.matchId,h.claim,h.encoded,h.grantDigest,h.revision,h.reportUntil,player_};
        nextLobby();
      } else if (mesh_) {
        const auto code=push->integer("code",0,65535).value_or(0);
        if (queueMesh() && !me_.empty() && !push->get("refusal") &&
            queueMeshRecoverable(code)) meshDisconnected();
        else meshAbort(false);
        return true;
      }
      if (rr_) omc_rr_socket(rr_,0); // a relayed match's packets drop until the room is back
      if (codeRoom() || roomLobby_) {
        if (hosted_) { meshEnd(); std::lock_guard lock(snapshot_); lobbyStatus_.clear(); }
        if (const auto* refusal=push->get("refusal")) { roomRefused(*refusal); return true; }
        if (str(*push,"reason")=="kicked") { fail("The host removed you from this room.",nullptr,"removed"); return true; }
        const auto closed=push->integer("code",0,65535).value_or(0);
        if (roomGone_) return true;
        if (str(*push,"reason")=="direct_retry" && retryDirect(*push)) return true;
        if (closed==4000) { roomEnded("This room is open in another window.","replaced"); return true; }
        if (closed==4001) { fail("The host removed you from this room.",nullptr,"removed"); return true; }
        if (closed==4003) {
          const auto why=str(*push,"reason");
          roomEnded(connError_.empty()?"This room can't be joined.":connError_,why.empty()?"refused":why); return true;
        }
        if (closed==4012) { roomEnded("The host left the room.","room_closed"); return true; }
        if (closed==4013) { roomClosed_=true; roomEnded("The host closed the room.","room_closed"); return true; }
        if (closed!=1000) { rejoin(); return true; }
      }
      if (phase_=="matched" && current_) {
        // The set ended while we were away. The next tick stops, and a running match keeps its link.
        if (set_ && setGone(*push,set_->goneAt,set_->kept)) { set_->gone=true; set_->until=loop_.now(); }
        if (!droppedAt_) platform_.log("YouGame: room socket closed (code "+std::to_string(push->integer("code",0,65535).value_or(0))+(set_?"); rejoining the set":"); requesting a fresh ticket"));
        rejoin();
      }
      else if (phase_=="queue" && push->integer("code",0,65535)==4001) fail("The match wasn't accepted.",nullptr,"declined");
      else if (phase_=="queue" && push->integer("code",0,65535)==4002) fail("Time ran out to accept the match.",nullptr,"accept_timeout");
      else if (phase_=="queue" && push->integer("code",0,65535)==4004 && randomTeams() && str(*push,"reason")=="pair_timeout")
        fail("The team search ended. Please try again.",nullptr,"pair_timeout");
      else if (phase_=="queue" && push->integer("code",0,65535)==4004 &&
               (!randomTeams() || str(*push,"reason")=="search_expired"))
        searchExpired();
      else if (phase_=="queue" && push->integer("code",0,65535)==1006 && (!accepted_.empty() || loop_.now()-ticketAt_>10000)) {
        reconnectQueue(false);
      }
      else if (phase_=="room") failMatch(connError_.empty()?"The match's room closed.":connError_,true,"room_closed");
      else fail(connError_.empty()?"Couldn't reach YouGame. Check your connection.":connError_,nullptr,connErrorCode_);
    }
  }
  return true;
}
bool Match::finishLink(bool closing) {
  if (!closing && finishingSet_) return false; // keep the rejoin pump running
  if (meshDone(closing)) { over(closing); return true; }
  if (phase_!="matched" || !current_ || !current_->finished) return false;
  bool taken; { std::lock_guard lock(snapshot_); taken=taken_; }
  if (!taken) { closeLink(); return false; }
  // done() can race a timer after Loop::turn took its batch. Let a receipt the driver posted before
  // it run first, or this match would report that it never started. Close is itself posted.
  if (!closing && !current_->drained) {
    if (!current_->completionQueued) {
      loop_.post([this,l=current_]{ l->drained=true; if (current_==l) finishLink(); });
      current_->completionQueued=true;
    }
    return false;
  }
  over(closing);
  return true;
}
void Match::tick() {
  pumpDeliveries();
  const auto now=loop_.now();
  // A socket coming up can be a background redial or just one peer in a group.
  // Wait for the game to take the whole match. A long wait expires the request.
  if (focusUntil_ && now>=focusUntil_) focusUntil_=0;
  if (focusUntil_ && phase_=="matched") {
    bool taken;
    { std::lock_guard lock(snapshot_); taken=taken_ && runningFind_==requestedFind_; }
    if (taken) {
      focusUntil_=0;
      platform_.bringToFront();
    }
  }
  if (waitingExpired()) return;
  std::vector<int64_t> expired;
  for (const auto& [id,p]:pending_) if (p.until<=now) expired.push_back(id);
  for (auto id:expired) line("yg "+Object().num("re",id).flag("ok",false).str("code","noAnswer").str("error","YouGame didn't answer. Try again.").text());
  if (resumeUntil_ && now>=resumeUntil_) {
    resumeUntil_=0;
    if (phase_=="queue" && !accepted_.empty()) { accepted_.clear(); show("queue",text_); }
  }
  if (finding_ && accountRetry_ && now>=accountRetry_) {
    accountRetry_=0;
    hello();
  } else if (finding_ && now-helloAt_>=5000) {
    if (helloTries_<6) hello(); else fail(active_.slug.empty()?NO_SLUG:ONLINE_UNAVAILABLE,nullptr,active_.slug.empty()?"bad_options":"unreachable");
  }
  // Four missed five-second pings leave time for the server's one-minute replay window.
  if (conn_ && mode_=="queue" && phase_=="queue" && now-queueHeardAt_>=20000)
    return reconnectQueue(true);
  if (conn_ && now-pingAt_>=5000) { pingAt_=now; send(conn_,Object().str("t","ping").num("at",phase_=="queue"?now-ticketAt_:0).text()); }
  if (awaitingRetry_ && now-goAt_>=comparisonLimit) return mismatch();
  if (comparing_ && held_ && now-goAt_>=comparisonLimit)
    return fail("The game comparison timed out. Search again.",nullptr,"timeout");
  if (held_ && now-heldPingAt_>=15000) { heldPingAt_=now; send(held_,Object().str("t","ping").num("at",now-goAt_).text()); }
  if (held_ && now-goAt_>100000) closeHeld();
  if (requeue_ && now-requeueAt_>=5000) { requeue_=false; closeHeld(); searchAgain(); }
  if (set_) {
    const bool waiting=flushSet();
    if (finishingSet_ && !waiting) return over(true);
  }
  // Closing a live room socket tells Rooms we left. Allow the full
  // replay window on this socket, including time lost to a second drop.
  if (interrupted_ && interrupted_->giveUpAt && now>=interrupted_->giveUpAt)
    return fail("Couldn't reconnect to the room.",nullptr,"unreachable");
  if (hosted_ && hosted_->reportUntil && now>=hosted_->reportUntil &&
      !(interrupted_ && interrupted_->giveUpAt)) {
    // Rooms allows 15 s from the first report. Bound our wait even if its verdict is lost.
    if (interrupted_) {
      hosted_->committed=false;
      nextLobby();
      return;
    }
    over(true);
    return;
  }
  if (mesh_) meshTick();
  if (phase_=="room" && !peer_.empty() && !droppedAt_) {
    if (myLink_.empty()) {
      const auto s=current_? current_->channel->state(current_->id):MatchChannel::Connecting;
      if (s!=MatchChannel::Connecting || now-linkAt_>22000) settle(s==MatchChannel::Up);
      else if (!current_ && !opening_) {
        bool released; { std::lock_guard lock(snapshot_); released=given_.expired(); }
        if (released) { const auto since=linkAt_; openLink(); linkAt_=since; }
      }
    } else if (peerLink_.empty() && ready_ && now-linkAt_>27000) { peerLink_="no"; peerSilent_=true; start(); }
  }
  if (preparingAt_ && (now-preparingAt_>60000 || now-preparingSince_>=900000)) stopPreparing(true);
  // A peer can arrive and leave while this seat is reconnecting. In
  // that case the room is paired but neither side can trigger a retry.
  // Direct also shows "room" while hello or the first ticket is pending. Only admission clears waitUntil_
  // and starts roomAt_. Retrying before then would discard the pending account answer.
  if (directUntil_ && !waitUntil_ && phase_=="room" && peer_.empty() && !droppedAt_ && now-roomAt_>45000 && retryDirect(V{})) return;
  if (phase_=="room" && mesh_ && now-roomAt_>60000) meshAbort(false,true);
  if (phase_=="room" && !ready_ && !room_.empty() && now-roomAt_>60000) failMatch("Your opponent didn't arrive. Try again.",true,"peer_silent");
  if (rr_ && omc_rr_relaying(rr_)) omc_rr_pump(rr_);
  if (finishLink()) return;
  if (phase_!="room" && phase_!="matched" && now-sweepAt_>=(phase_=="idle"?5000:30000)) sweepReceipts(false);
  if (busyAt_ && now>=busyAt_ && (!droppedAt_ || now-droppedAt_<20000)) {
    busyAt_=0;
    ticket(droppedAt_!=0);
  }
  if ((phase_=="matched" || ((codeRoom() || roomLobby_ || queueMesh()) && phase_=="room")) && droppedAt_) {
    if (queueMesh()) {
      // A fully restarted room holds all seats for at most 90 seconds.
      // The arrival and verdict deadlines above still win.
      if (now-droppedAt_>=90000) return meshAbort(false,true);
      if (conn_ && welcomeUntil_ && now>=welcomeUntil_) {
        closeConn(conn_); welcomeUntil_=0; rejoin();
      }
    } else if (set_) {
      // A healthy peer link can outlive the room. Stop attempting admission
      // once the set is over without cutting that link.
      if (now>=set_->until) {
        closeConn(conn_); droppedAt_=rejoinAt_=welcomeUntil_=0;
        return;
      }
      if (conn_ && welcomeUntil_ && now>=welcomeUntil_ && (localBroker() || set_->accepted)) {
        closeSocket(std::exchange(conn_,0),localBroker(),true); welcomeUntil_=0; rejoin();
      }
    } else if (now-droppedAt_>=20000) {
      if (retryDirect(V{})) return;
      if ((codeRoom() || roomLobby_) && phase_=="room") return fail("Couldn't reconnect to the room.",nullptr,"unreachable");
      platform_.log("YouGame: room socket didn't come back in 20 s; leaving the room");
      return cancel();
    }
    if (!conn_ && rejoinAt_ && now>=rejoinAt_) {
      rejoinAt_=0;
      // go.ticket covers the whole set. Never exchange it for a short
      // search ticket, even when the original search is long expired.
      if (set_ || queueMesh()) return connect(room_);
      // A guest's POST gets a ticket. Only opening the queue socket would start a new search.
      ticket(true);
    }
  }
}
std::string Match::matchedStatus(const char* error) const {
  auto status=Object().str("phase","matched").flag("queued",false).str("text","Match ready.").str("opponent",opponent_);
  if (!matchedRoomIdentity_.empty()) status.str("identity",matchedRoomIdentity_);
  if (!matchedAccount_.empty()) status.str("account",matchedAccount_);
  if (error) status.str("error",error).str("code","other");
  return status.text();
}
int Match::take(void* out,size_t cap) {
  std::lock_guard lock(snapshot_);
  if (failed_) return -1;
  if (runningFind_!=requestedFind_ || output_.empty() || !handed_) return 0; // link must reach the driver before it can consume a ticket
  if (!out || cap<output_.size()) {
    status_=matchedStatus("The match ticket buffer is too small; use a larger buffer.");
    return -2; // keep it for a larger buffer
  }
  const auto n=output_.size(); std::memcpy(out,output_.data(),n); wipe(output_); taken_=true; status_=matchedStatus(); return int(n);
}
int Match::status(char* out,size_t cap) const {
  std::lock_guard lock(snapshot_);
  const bool welcomed=runningFind_==requestedFind_ && creatingRoom_ && roomOpen_;
  std::string extra=welcomed?",\"room_welcomed\":true":",\"room_welcomed\":false";
  if (runningFind_==requestedFind_) {
    extra+=roomStatus_;
    if (!roomLeft_.empty()) extra+=",\"room_left\":"+json::quote(roomLeft_);
    if (!heldInvite_.empty()) extra+=",\"invite\":"+heldInvite_;
    if (comparisonId_) extra+=",\"comparison_id\":"+std::to_string(comparisonId_);
    if (welcomed) extra+=",\"room_code\":"+json::quote(upperCode(openAlias_));
    if (otherVersion_) extra+=",\"other_version\":"+std::to_string(otherVersion_);
    if (!lobbyStatus_.empty()) extra+=",\"lobby\":"+lobbyStatus_;
    if (!roomError_.empty()) extra+=",\"room_error\":"+json::quote(roomError_);
    if (!pairStatus_.empty()) extra+=",\"pair\":"+pairStatus_;
    if (cup_) extra+=",\"cup\":"+cup_->status;
    if (set_) extra+=",\"set\":"+set_->info;
  }
  if (!setResult_.empty()) extra+=",\"set_result\":"+setResult_;
  if (newerVersion_) extra+=",\"newer_version\":true";
  const auto n=status_.size()+extra.size();
  if (!out || cap<=n) return -int(n+1);
  std::memcpy(out,status_.data(),status_.size()-1);
  std::memcpy(out+status_.size()-1,extra.data(),extra.size());
  out[n-1]='}'; out[n]=0; return int(n);
}
int Match::link(void* out) {
  std::lock_guard lock(snapshot_);
  if (runningFind_!=requestedFind_ || !out || !current_ || handed_ || phase_!="matched") return 0;
  const auto calls=current_->give(); std::memcpy(out,&calls,sizeof calls); handed_=true; given_=current_; return 1;
}
int Match::next(std::string& phase,std::string& text,void* link,std::string& ticket,size_t max) {
  wipe(ticket); // the caller's previous ticket
  std::lock_guard lock(snapshot_);
  phase=shownPhase_; text=text_;
  const bool changed=shown_!=seen_; seen_=shown_;
  if (failed_) return changed?3:0;
  if (runningFind_!=requestedFind_) return changed?1:0;
  if (link && current_ && !handed_ && phase_=="matched" && output_.size()>max) {
    wipe(output_); failed_=true; text_="The match ticket is too large for this game."; ++shown_; // never a silent hang
    status_=Object().str("phase",phase_).flag("queued",false).str("text",text_).str("error",text_).str("code","other").text();
    phase=phase_; text=text_; seen_=shown_; return 3;
  }
  if (link && current_ && !handed_ && phase_=="matched" && !output_.empty()) {
    const auto calls=current_->give(); std::memcpy(link,&calls,sizeof calls);
    handed_=true; given_=current_; ticket=output_; wipe(output_); taken_=true;
    return 2;
  }
  return changed?1:0;
}
} // namespace ygonline
