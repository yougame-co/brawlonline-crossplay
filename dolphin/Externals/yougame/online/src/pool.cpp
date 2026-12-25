#include "pool.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include "match.hpp"

namespace ygonline {
namespace {
using V = json::Value;
constexpr auto site = "staging.yougame.co";
constexpr auto hex = "0123456789abcdef";
constexpr auto lower = "abcdefghijklmnopqrstuvwxyz0123456789-";
constexpr auto ident = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
constexpr int64_t limit = 9007199254740991LL;
// Server clock skew tolerance: 5 seconds inside Rooms' 30-second acceptance window.
constexpr int64_t seatWriteLifetimeMs = 25'000;
constexpr auto capability = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._:+-";
constexpr auto invalid = "Invalid pool request. Check the listing and seat.";
constexpr auto badReply = "The pool sent an invalid reply. Recover the claim before continuing.";
constexpr auto badProof = "The pool signature didn't match. Check the registered member key.";
constexpr auto buildChanged = "This search's program check changed. Withdraw this seat and start a new search.";
constexpr auto stillPlaying = "This player is still in an earlier match. Exit that claim and seat, then search again.";
std::string str(const V& v, const char* name) { return v.str(name).value_or(""); }
std::string safe(const char* s) { return s ? s : ""; }
void copy(char* to, const std::string& s) { std::memcpy(to, s.c_str(), s.size() + 1); }
bool word(const std::string& s, const char* allowed, size_t max, size_t min = 1) {
  return s.size() >= min && s.size() <= max && s.find_first_not_of(allowed) == std::string::npos;
}
bool alias(const std::string& s) { return word(s, hex, 32, 32); }
bool member(const std::string& s) {
  const auto split = s.find(':');
  return split != s.npos && word(s.substr(0,split), lower, 80) && word(s.substr(split+1), lower, 32);
}
bool owner(const std::string& s) {
  const auto split=s.find(":seat-");
  return member(s) || (split!=s.npos && word(s.substr(0,split),lower,80) && alias(s.substr(split+6)));
}
template<class Clock> int64_t millis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
std::string unhex(const std::string& s, size_t n) {
  if (!word(s, hex, n*2, n*2)) return {};
  std::string out;
  for (size_t i=0; i<s.size(); i+=2)
    out += char(16*(std::strchr(hex,s[i])-hex) + (std::strchr(hex,s[i+1])-hex));
  return out;
}
std::string proof(const std::string& path, const std::string& owner, const std::string& body) {
  return "[\"pool-proof-1\"," + json::quote(path) + "," + json::quote(owner) + "," + body + "]";
}
std::string playerProof(const std::string& path, const std::string& owner, const std::string& body) {
  return "[\"pool-player-1\",\"" + std::string(site) + "\"," + json::quote(path) + "," + json::quote(owner) + "," + body + "]";
}
std::string ballot(const V& offer, const std::string& seat) {
  return Object().raw("Offer",dump(offer)).str("Seat",seat).flag("Yes",true).text();
}
// Reject ambiguous JSON before signing. The host projects fields into this order.
template<class Names> bool fields(const V& v, const Names& names) {
  if (v.object.size()!=names.size()) return false;
  size_t i=0;
  for (auto name:names) if (v.object[i++].first!=name) return false;
  return true;
}
bool fields(const V& v, std::initializer_list<const char*> names) { return fields<decltype(names)>(v,names); }
// Optional capability tokens, exactly as Rooms accepts them. Kept byte for byte.
bool caps(const V& v) {
  return v.type==V::Type::Array && v.array.size()<=64 && std::all_of(v.array.begin(),v.array.end(),[](const V& c) {
    return c.type==V::Type::String && word(c.string,capability,64);
  });
}
bool entry(const V& v) {
  const auto name=str(v,"Owner"), id=str(v,"ID");
  std::vector<const char*> names{"ID","Owner","Declaration","Region","Rating","Seq","Until","Withdraw"};
  const bool seat=!member(name);
  if (seat) names.push_back("BuildID");
  const auto* capabilities=v.get("Caps");
  if (capabilities) names.push_back("Caps");
  if (!fields(v,names) || (capabilities && !caps(*capabilities))) return false;
  if (seat) {
    const auto build=str(v,"BuildID");
    if (build.size()<9) return false;
    const auto sha=build.substr(9,64);
    if (!owner(name) || name.substr(name.find(':')+1)!="seat-"+id ||
        !word(sha,hex,64,64) || (build!="verified:"+sha && build!="declared:"+sha+":0")) return false;
  }
  return alias(id) && word(str(v,"Declaration"),hex,64,64) &&
    v.str("Region") && word(str(v,"Region"),ident,32,0) && v.integer("Rating",-limit,limit) &&
    v.integer("Seq",1,limit) && v.integer("Until",1,limit) && v.flag("Withdraw").has_value();
}
std::string transportError(const Answer& a, const char* fallback) {
  if (a.code=="signedOut" || a.code=="signed_out") return "The player is signed out. Sign in to YouGame.";
  if (a.code=="wrong_game") return "This pool needs its staging game. Open the registered listing on staging.";
  if (a.code=="build_replaced") return "This copy is out of date. Download the latest game.";
  if (a.code=="bad_pool") return "The app refused this pool request. Start a fresh search on staging.";
  if (a.code=="unreachable" || a.code=="offline") return "Can't reach the pool. Check your connection.";
  return fallback;
}
std::string failure(int status, const V& body, int kind) {
  if (body.str("code")=="seat_mode_off") return "Seat mode is unavailable on this pool.";
  if (body.str("code")=="needs_omc1") return "This mode needs a newer match format. Choose a two-player mode.";
  if (body.str("code")=="unsupported_player_count") return "This mode has the wrong player count. Choose a two-player mode.";
  if (status==429) return "Too many pool requests. Wait a second before retrying.";
  if (kind==YG_POOL_REGISTER) {
    if (status==503) return "The site couldn't register this pool. Retry after the site's registration fix is deployed.";
    if (status==401 || status==403) return "Only the listing owner can register this pool. Submit it from the owner's game page.";
    if (status==409) return "That service name is already bound. Choose a new service name.";
    return "The site refused this member. Check the listing's shared mode.";
  }
  if (status==409 && kind==YG_POOL_ENTRY) return "This search expired or its seat is busy. Check the current reservation.";
  if (status==409 && kind==YG_POOL_STARTED) return "This start is stale. Recover the claim before playing.";
  if (status==400 && kind==YG_POOL_CLAIM) return "The offer is invalid or expired. Propose a fresh offer within five seconds.";
  if (status==403) return "The pool refused this proof. Check the member and player signatures.";
  if (status==404) return "This claim isn't available. Check its ID and participating member.";
  if (status==409) return "The seat or offer changed. Recover the claim before continuing.";
  if (status==400 || status==413) return invalid;
  return "The pool didn't answer. Retry the same request.";
}
} // namespace

std::shared_ptr<Pool> Pool::open(const yg_pool_config& c, PoolSend send, char* error, const PoolFind* find) {
  auto p=std::make_shared<Pool>();
  p->game_=safe(c.game);
  p->member_=p->game_+":"+(find ? "seat-"+safe(c.seat) : safe(c.service));
  // A seat declares only what its ticket signs. Rooms refuses any other declaration.
  p->declaration_=find ? matchHex(omcSha256(poolSeatDeclaration(find->ticket))) : safe(c.declaration);
  if (find && poolSeatDeclaration(find->ticket).empty()) p->declaration_.clear();
  p->profile_=safe(c.profile);
  p->fingerprint_=safe(c.fingerprint);
  p->mode_=safe(c.mode);
  p->seat_=safe(c.seat);
  p->channel_=safe(c.channel);
  p->pool_=safe(c.pool);
  if ((!find && (!member(p->member_) || !c.session_seed)) || !word(p->game_,lower,80) || !alias(p->seat_) ||
      !word(p->declaration_,hex,64,64) || !word(p->fingerprint_,hex,64,64) ||
      !word(p->mode_,"abcdefghijklmnopqrstuvwxyz0123456789_-",32) ||
      !word(p->channel_,"abcdefghijklmnopqrstuvwxyz0123456789._-",32,0) ||
      !word(p->pool_,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._:-",64) ||
      p->profile_.empty() || p->profile_.size()>63 ||
      !std::all_of(p->profile_.begin(),p->profile_.end(),[](unsigned char c){return c>=32 && c<=126;}) ||
      !c.key || !send) {
    if (error) copy(error,invalid);
    return {};
  }
  if (find) {
    p->seatMode_=true; p->session_=find->session;
    p->ticket_=find->ticket; p->issued_=find->issued; p->build_=find->build;
    p->engineRelease_=find->engineRelease;
  } else {
    std::string seed(reinterpret_cast<const char*>(c.session_seed),32);
    p->session_=std::make_shared<OmcSession>(seed);
    crypto_wipe(seed.data(),seed.size());
  }
  p->guest_=c.guest!=0;
  p->ctx_=c.ctx; p->sign_=c.sign; p->key_=c.key; p->ownerPost_=c.owner_post;
  p->send_=std::move(send);
  if (error) *error=0;
  return p;
}
void Pool::finish(Work job, std::string error) {
  job->error=std::move(error);
  job->headers=Object{};
  if (!job->error.empty() && job->reason!="busy") job->body.clear();
  std::lock_guard guard(lock_);
  answers_.push_back(std::move(job));
}
int Pool::registered(int status, const char* response, char* error) const {
  auto v=json::parse(safe(response)).value_or(V{});
  const bool ok=!seatMode_ && status==200 && v.str("member")==member_ && v.str("declaration")==declaration_ &&
                v.str("url")=="https://rooms-staging.yougame.co/pool";
  if (error) copy(error, ok ? "" : status==200 ? badReply : failure(status,v,YG_POOL_REGISTER));
  return ok;
}
// The BuildID a ticket supports for this handle: the site's check, or our own declaration.
std::string Pool::implied(const std::string& ticket) const {
  const auto verified=poolProgram(ticket);
  if (!verified.empty()) return "verified:"+verified;
  return build_.rfind("declared:",0)==0 ? build_ : "";
}
int Pool::submit(const yg_pool_request& r) {
  auto job=std::make_shared<Job>();
  job->kind=r.kind;
  const auto fail=[&](const char* why) { finish(job,why); return 1; };
  if (seatMode_ && (r.kind==YG_POOL_REGISTER || r.signature)) return fail(invalid);
  const auto body=safe(r.body), extra=safe(r.extra);
  if (body.size()>32768 || extra.size()>32768) return fail(invalid);
  auto v=json::parse(body).value_or(V{});
  auto own=[&](const V& e) {
    return entry(e) && e.str("Owner")==member_ && e.str("ID")==seat_ && e.str("Declaration")==declaration_ &&
      (!seatMode_ || e.str("BuildID")==build_);
  };
  auto offer=[&](const V& o) {
    if (!fields(o,{"ID","Member","Roster","Until"}) || !word(str(o,"ID"),ident,128) ||
        !owner(str(o,"Member")) || !o.integer("Until",1,limit)) return false;
    const auto& seats=o.get("Roster")->array;
    return seats.size()==2 && std::all_of(seats.begin(),seats.end(),entry) &&
      str(seats[0],"ID")!=str(seats[1],"ID") && std::any_of(seats.begin(),seats.end(),own);
  };
  auto& path=job->path;
  job->body=body;
  switch (r.kind) {
    case YG_POOL_REGISTER:
      job->body=Object().raw("channel",channel_.empty()?"null":json::quote(channel_))
        .str("declaration",declaration_).str("host",site).str("member",member_).str("mode",mode_).str("pool",pool_).text();
      break;
    case YG_POOL_ENTRY:
      if (!own(v)) return fail(invalid);
      path="/entries"; break;
    case YG_POOL_LIST: case YG_POOL_RECOVER: {
      const bool list=r.kind==YG_POOL_LIST;
      if (r.until<=0 || r.until>limit || (list ? !body.empty() && !alias(body) : !word(body,ident,128)))
        return fail(invalid);
      path=list ? "/entries" : "/claims/"+body;
      Object read;
      if (list) { read.str("Seat",seat_); job->headers.str("Seat",seat_); }
      read.num("Until",r.until);
      job->until=r.until;
      job->headers.str("Until",std::to_string(r.until));
      if (list && !body.empty()) { read.str("After",body); job->headers.str("After",body); }
      job->body=read.text();
      break;
    }
    case YG_POOL_OFFER: case YG_POOL_CHOOSE: case YG_POOL_CLAIM: case YG_POOL_REPLY: case YG_POOL_STARTED:
      if (!offer(v) || dump(v)!=body) return fail(invalid);
      if (r.kind==YG_POOL_OFFER || r.kind==YG_POOL_REPLY) {
        if (r.kind==YG_POOL_REPLY) {
          if (!word(extra,ident,127)) return fail(invalid);
          job->reason=extra;
        }
        finish(job); return 1;
      }
      job->expected=body;
      if (r.kind==YG_POOL_CHOOSE) { path="/choices"; job->body=ballot(v,seat_); }
      if (r.kind==YG_POOL_STARTED) { path="/started"; job->body=Object().str("ID",str(v,"ID")).str("Seat",seat_).text(); }
      if (r.kind==YG_POOL_CLAIM) {
        const auto choices=json::parse(extra);
        if (v.str("Member")!=member_ || !choices || choices->object.size()!=2) return fail(invalid);
        for (auto& e:v.get("Roster")->array)
          if (omcDecodeBase64(str(*choices,str(e,"ID").c_str())).size()!=64) return fail(invalid);
        path="/claims"; job->headers.str("Pool-Choices",omcBase64(extra));
      }
      break;
    case YG_POOL_VOTE:
      if (!fields(v,{"Offer","Seat","Yes"}) || !offer(*v.get("Offer")) || !v.flag("Yes").has_value() || v.str("Seat")!=seat_) return fail(invalid);
      job->expected=dump(*v.get("Offer")); path="/votes"; break;
    case YG_POOL_CANCEL:
      if (v.type!=V::Type::String || !word(v.string,ident,128)) return fail(invalid);
      path="/cancel"; break;
    case YG_POOL_EXIT: case YG_POOL_DIDNT_START:
      if (!fields(v,{"ID","Seat"}) || !word(str(v,"ID"),ident,128)) return fail(invalid);
      // After a restart, a seat exits its earlier alias by claim ID (the busy event names both).
      job->recovery=seatMode_ && r.kind==YG_POOL_EXIT && v.str("Seat")!=seat_;
      if (v.str("Seat")!=seat_ && (!job->recovery || !alias(str(v,"Seat")))) return fail(invalid);
      path=r.kind==YG_POOL_EXIT ? "/exit" : "/didnt-start"; break;
    default: return fail(invalid);
  }
  if ((r.kind==YG_POOL_ENTRY || r.kind==YG_POOL_VOTE || r.kind==YG_POOL_CANCEL ||
       r.kind==YG_POOL_EXIT || r.kind==YG_POOL_DIDNT_START) && dump(v)!=body) return fail(invalid);
  const auto bytes=path.empty() ? job->body : proof(path,member_,job->body);
  if (seatMode_) {
    if (r.kind==YG_POOL_CHOOSE) {
      job->body=job->expected; job->signature=omcBase64(session_->sign(bytes));
      finish(job); return 1;
    }
    if (r.kind==YG_POOL_VOTE) job->headers.str("Pool-Vote",omcBase64(session_->sign(bytes)));
    admit(job);
    return 1;
  }
  unsigned char sig[64], key[32];
  if (r.signature) std::memcpy(sig,r.signature,64);
  else if (!sign_ || !sign_(ctx_,bytes.data(),bytes.size(),sig)) return fail(badProof);
  if (!key_(ctx_,member_.c_str(),key) ||
      crypto_ed25519_check(sig,key,reinterpret_cast<const uint8_t*>(bytes.data()),bytes.size())) return fail(badProof);
  const auto signature=omcBase64(std::string(reinterpret_cast<char*>(sig),64));
  if (r.kind==YG_POOL_REGISTER) {
    job->body=Object().str("service",member_.substr(game_.size()+1)).str("key",omcBase64(std::string(reinterpret_cast<char*>(key),32)))
      .str("signature",signature).str("declaration",declaration_).str("pool",pool_).str("mode",mode_)
      .raw("channel",channel_.empty()?"null":json::quote(channel_)).text();
    const auto url="https://staging.yougame.co/api/games/"+game_+"/pool-member";
    if (!ownerPost_ || !ownerPost_(ctx_,url.c_str(),job->body.c_str()))
      return fail("The owner service isn't connected. Register this member from the listing owner's site session.");
    finish(job); return 1;
  }
  if (r.kind==YG_POOL_CHOOSE) {
    job->body=job->expected; job->signature=signature;
    finish(job); return 1;
  }
  job->headers.str("Member",member_).str("Signature",signature);
  if (r.kind==YG_POOL_ENTRY) admit(job);
  else {
    if (r.kind==YG_POOL_VOTE || r.kind==YG_POOL_STARTED || r.kind==YG_POOL_EXIT || r.kind==YG_POOL_DIDNT_START)
      job->headers.str("Player-Signature",omcBase64(session_->sign(playerProof(path,member_,job->body))));
    request(job);
  }
  return 1;
}

// Get admission using Find's actual ticket routes, then delegate the session
// to the current player. Never let the private ticket reach another member.
void Pool::admit(Work job) {
  if (seatMode_) {
    std::string cached;
    {
      std::lock_guard guard(lock_);
      if (millis<std::chrono::steady_clock>()-issued_<240000) cached=ticket_;
    }
    if (!cached.empty()) return admitted(job,cached);
  }
  if (!guest_ && !channel_.empty())
    return finish(job,"Signed-in searches use the default line. Choose the member registered without a channel.");
  const auto pub=matchHex(session_->publicKey());
  Object ticket;
  ticket.str("type",guest_?"omcQueue":"mpTicket").str("mode",mode_).str("omc_fingerprint",fingerprint_);
  // Renew on the same line as Find, including withdrawals signed for the original declaration.
  if (engineRelease_) ticket.str("omc_engine_release",*engineRelease_);
  if (guest_) ticket.str("profile",profile_).str("name",pool_).str("channel",channel_);
  else ticket.num("players",2).flag("ranked",false).str("omc_session",pub)
    .raw("lobby",Object().num("version",1).num("minPlayers",2).num("maxLocalPlayers",1).str("compatibility",pool_).text());
  send_(*json::parse(ticket.text()),guest_?session_:nullptr,[self=shared_from_this(),job](Answer a) {
    const auto raw=str(json::parse(a.result).value_or(V{}),"ticket");
    if (!a.ok || raw.empty() || raw.size()>32768) {
      return self->finish(job,transportError(a,"Couldn't get a search ticket. Check the game's shared mode."));
    }
    if (self->seatMode_ && self->implied(raw)!=self->build_) {
      // The program lookup can time out on one renewal. Ask again once, then keep using the
      // previous ticket while it still covers a write. Otherwise only a withdrawal may proceed.
      if (!job->renewed) { job->renewed=true; return self->admit(job); }
      std::string old;
      { std::lock_guard guard(self->lock_); old=self->ticket_; }
      if (poolTicketExpiry(old)*1000>millis<std::chrono::system_clock>()+30000) return self->admitted(job,old);
      const auto e=json::parse(job->body);
      if (job->kind!=YG_POOL_ENTRY || !e || e->flag("Withdraw")!=true) return self->finish(job,buildChanged);
      return self->admitted(job,raw);
    }
    if (self->seatMode_) {
      std::lock_guard guard(self->lock_);
      self->ticket_=raw;
      self->issued_=millis<std::chrono::steady_clock>();
    }
    self->admitted(job,raw);
  });
}
void Pool::admitted(Work job,const std::string& raw) {
  job->headers.str("Pool-Ticket",raw);
  if (job->kind!=YG_POOL_ENTRY) return request(job,raw);
  auto seat=Object().str("type","playerSeat").str("profile",profile_).str("session",matchHex(session_->publicKey())).flag("guest",guest_);
  send_(*json::parse(seat.text()),nullptr,[self=shared_from_this(),job,raw](Answer a) {
    const auto v=json::parse(a.result).value_or(V{});
    const auto player=unhex(str(v,"player"),32), delegation=unhex(str(v,"delegation"),64);
    const auto until=v.integer("notAfter",1,limit);
    if (!a.ok || player.empty() || delegation.empty() || !until)
      return self->finish(job,"Couldn't confirm the player. Start a new search.");
    const auto message=omcDelegationBytes(self->profile_,self->session_->publicKey(),0,*until);
    if (crypto_ed25519_check(reinterpret_cast<const uint8_t*>(delegation.data()),
        reinterpret_cast<const uint8_t*>(player.data()),reinterpret_cast<const uint8_t*>(message.data()),message.size()))
      return self->finish(job,"The player delegation didn't match. Start a fresh search.");
    if (!self->seatMode_) {
      std::string expires;
      for (int shift=56;shift>=0;shift-=8) expires+=char(uint64_t(*until)>>shift);
      job->identitySuffix=matchHex(player+expires+delegation);
      const auto voucher=str(v,"voucher");
      if (voucher.size()<=2048 && !unhex(voucher,voucher.size()/2).empty()) job->voucher=voucher;
    }
    const auto fp=omcBase64(unhex(self->fingerprint_,32)), pk=omcBase64(player);
    auto grant=playerProof("/entries",self->member_,job->body);
    grant.pop_back();
    grant+=","+json::quote(matchHex(omcSha256(raw)))+","+json::quote(self->profile_)+","+json::quote(self->mode_)+
           ","+json::quote(fp)+","+json::quote(pk)+"]";
    auto row=Object().str("player",pk).num("notAfter",*until).str("delegation",omcBase64(delegation));
    auto identity=Object().str("session",omcBase64(self->session_->publicKey())).str("profile",self->profile_)
      .str("mode",self->mode_).str("fingerprint",fp).raw("seats","["+row.text()+"]")
      .str("sig",omcBase64(self->session_->sign(grant)));
    job->headers.str("Pool-Identity",omcBase64(identity.text()));
    self->request(job,raw);
  });
}
void Pool::request(Work job,const std::string& raw) {
  if (seatMode_) {
    std::string id="null";
    if (!job->until) {
      // One fresh session per Find, one counter across handles. A transport
      // retry reuses the entire signed envelope in dispatch().
      static std::atomic<uint64_t> next{0};
      const auto nonce=matchHex(omcSha256(session_->publicKey()+std::to_string(++next))).substr(0,32);
      id=json::quote(nonce);
      job->until=millis<std::chrono::system_clock>()+seatWriteLifetimeMs;
      job->headers.str("Pool-Request",nonce).str("Until",std::to_string(job->until));
    }
    const auto method=job->kind==YG_POOL_LIST || job->kind==YG_POOL_RECOVER ? "GET" : "POST";
    const auto bytes="[\"pool-seat-1\",\""+std::string(site)+"\",\""+method+"\","+json::quote(job->path)+","+
      json::quote(matchHex(omcSha256(raw)))+","+id+","+std::to_string(job->until)+","+job->body+"]";
    job->headers.str("Pool-Signature",omcBase64(session_->sign(bytes)));
  }
  dispatch(job);
}
void Pool::dispatch(Work job) {
  auto wire=Object().str("type","poolMember").str("path",job->path).raw("headers",job->headers.text());
  if (job->kind!=YG_POOL_LIST && job->kind!=YG_POOL_RECOVER) wire.str("body",job->body);
  auto v=json::parseLoose(wire.text());
  if (!v) return finish(job,invalid);
  send_(std::move(*v),nullptr,[self=shared_from_this(),job](Answer a){ self->receive(job,std::move(a)); });
}
void Pool::receive(Work job, Answer a) {
  auto reply=json::parseLoose(a.result).value_or(V{});
  job->status=int(reply.integer("status",0,599).value_or(0));
  if (seatMode_ && !job->retried && job->until>millis<std::chrono::system_clock>() &&
      (a.ok ? !job->status || job->status>=500 : a.code=="unreachable" || a.code=="unavailable" || a.code=="noAnswer")) {
    job->retried=true;
    return dispatch(job);
  }
  if (!a.ok) return finish(job,transportError(a,"The pool connection closed. Reconnect to YouGame."));
  auto body=str(reply,"body");
  auto v=json::parse(body).value_or(V{});
  if (job->status==409 && job->kind==YG_POOL_ENTRY && seatMode_ && v.str("code")=="busy" &&
      word(str(v,"Claim"),ident,128) && alias(str(v,"Seat"))) {
    job->reason="busy";
    job->body=Object().str("ID",str(v,"Claim")).str("Seat",str(v,"Seat")).text();
    return finish(job,stillPlaying);
  }
  if (job->status!=200) return finish(job,failure(job->status,v,job->kind));
  if (body.size()>65536 || v.type!=V::Type::Object) return finish(job,badReply);
  if (job->kind==YG_POOL_ENTRY) {
    if (dump(v)!=job->body) return finish(job,badReply);
  } else if (job->kind==YG_POOL_LIST) {
    job->next=str(reply,"next");
    if (!job->next.empty() && !alias(job->next)) return finish(job,badReply);
    for (auto& [id,e]:v.object) if (!entry(e) || e.str("ID")!=id) return finish(job,badReply);
  } else {
    const auto* o=v.get("Offer");
    const auto request=json::parse(job->body).value_or(V{});
    const auto id=job->kind==YG_POOL_RECOVER ? job->path.substr(8) :
                  job->kind==YG_POOL_CANCEL ? request.string : str(request,"ID");
    if (!o || !fields(*o,{"ID","Member","Roster","Until"}) || !word(str(*o,"ID"),ident,128) ||
        !owner(str(*o,"Member")) || !o->integer("Until",1,limit) ||
        !v.get("Votes") || v.get("Votes")->type!=V::Type::Object ||
        (!job->expected.empty() ? dump(*o)!=job->expected : o->str("ID")!=id)) return finish(job,badReply);
    const auto& roster=o->get("Roster")->array;
    const auto mine=job->recovery ? str(request,"Seat") : seat_;
    const auto me=seatMode_ ? game_+":seat-"+mine : member_;
    if (roster.size()!=2 || !std::all_of(roster.begin(),roster.end(),entry) ||
        roster[0].str("ID")==roster[1].str("ID") ||
        !std::any_of(roster.begin(),roster.end(),[&](const V& e) {
          return e.str("Owner")==me && e.str("ID")==mine && e.str("Declaration")==declaration_;
        })) return finish(job,badReply);
    const auto status=str(v,"Status");
    if (status!="held" && status!="committed" && status!="cancelled" && status!="expired" && status!="declined")
      return finish(job,badReply);
    if (job->kind==YG_POOL_STARTED && status!="committed") return finish(job,badReply);
    if (status=="committed" ? omcDecodeBase64(str(v,"Ticket")).empty() : v.get("Ticket")!=nullptr) return finish(job,badReply);
    if (v.get("Reason")) {
      if (status!="cancelled" || v.str("Reason")!="failed_start") return finish(job,badReply);
      job->reason="failed_start";
    }
  }
  job->body=std::move(body);
  finish(job);
}
// The key lookup belongs to the owner, on Poll's thread. An HTTP response is
// not by itself proof of a unanimous commit.
bool Pool::verified(const V& v) const {
  const auto& offer=*v.get("Offer");
  const auto& votes=*v.get("Votes");
  const auto& roster=offer.get("Roster")->array;
  if (votes.object.size()!=roster.size()) return false;
  for (auto& e:roster) {
    const auto owner=str(e,"Owner"), id=str(e,"ID");
    const auto sig=omcDecodeBase64(str(votes,id.c_str()));
    const auto bytes=proof("/votes",owner,ballot(offer,id));
    uint8_t key[32];
    if (seatMode_ && owner==member_) std::memcpy(key,session_->publicKey().data(),32);
    else if (!key_(ctx_,owner.c_str(),key)) return false;
    if (sig.size()!=64 ||
        crypto_ed25519_check(reinterpret_cast<const uint8_t*>(sig.data()),key,
                             reinterpret_cast<const uint8_t*>(bytes.data()),bytes.size())) return false;
  }
  return true;
}
int Pool::read(yg_pool_event& event) {
  Work job;
  {
    std::lock_guard guard(lock_);
    if (answers_.empty()) return 0;
    job=std::move(answers_.front()); answers_.pop_front();
  }
  crypto_wipe(&event,sizeof event);
  event.kind=job->kind; event.status=job->status;
  // A recovery exit releases a seat whose session is gone. It never yields a ticket to play.
  if (job->error.empty() && job->status==200 && job->kind!=YG_POOL_ENTRY && job->kind!=YG_POOL_LIST) {
    auto v=json::parse(job->body);
    if (!v || (v->str("Status")=="committed" && !job->recovery && !verified(*v))) job->error=badProof;
  }
  if (!job->error.empty()) {
    copy(event.error,job->error); copy(event.reason,job->reason); copy(event.body,job->body);
    return 1;
  }
  copy(event.identity_suffix,job->identitySuffix); copy(event.voucher,job->voucher);
  copy(event.next,job->next); copy(event.signature,job->signature);
  copy(event.reason,job->reason); copy(event.body,job->body);
  return 1;
}
} // namespace ygonline
