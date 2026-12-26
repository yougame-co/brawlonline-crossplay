#include "player_key.hpp"
#include "omc_sign.hpp"
#include <algorithm>
#include <ctime>
#include "../third_party/monocypher/monocypher-ed25519.h"

namespace ygonline {
namespace {
std::string hex(const uint8_t* p, size_t n) {
  static const char h[] = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < n; ++i) { out += h[p[i] >> 4]; out += h[p[i] & 15]; }
  return out;
}
bool unhex(const std::string& s, uint8_t* p, size_t n) {
  if (s.size() != n * 2) return false;
  auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
  for (size_t i = 0; i < n; ++i) {
    int a = digit(s[i * 2]), b = digit(s[i * 2 + 1]);
    if (a < 0 || b < 0) return false;
    p[i] = static_cast<uint8_t>(a * 16 + b);
  }
  return true;
}
void wipe(std::string& s) { if (!s.empty()) crypto_wipe(s.data(), s.size()); }
}

struct PlayerKeys::Key {
  uint8_t secret[64]{}, publicKey[32]{};
  std::string voucher;
  int64_t until = 0;
  ~Key() { crypto_wipe(secret, sizeof secret); }
  std::string sign(const std::string& message) const {
    uint8_t signature[64];
    crypto_ed25519_sign(signature, secret, reinterpret_cast<const uint8_t*>(message.data()), message.size());
    return hex(signature, sizeof signature);
  }
};
PlayerKeys::PlayerKeys(Loop& loop, Platform& platform, std::string site, std::function<int64_t()> now)
    : loop_(loop), platform_(platform), site_(std::move(site)), now_(now ? std::move(now) : [] { return std::time(nullptr); }) {}
PlayerKeys::~PlayerKeys() { *alive_ = false; }

bool PlayerKeys::valid(const json::Value& m) {
  const std::string profile = m.str("profile").value_or(""), session = m.str("session").value_or("");
  uint8_t publicKey[32];
  return (!m.get("seat") || m.integer("seat", 0, 7)) && !profile.empty() && profile.size() <= 63 && std::all_of(profile.begin(), profile.end(), [](unsigned char c) { return c >= 32 && c <= 126; }) && unhex(session, publicKey, 32);
}

std::string PlayerKeys::slot(const std::string& slug, const std::string& profile, const std::string& account,
                             const std::string& testScope, int seat) const {
  auto name = testScope.empty() ? site_ + "/player/" + slug + "/" + profile + "/" + (account.empty() ? "guest" : account)
                                : site_ + "/test-replay/" + testScope;
  if (seat) name += "/seat/" + std::to_string(seat);
  return name;
}
Answer PlayerKeys::repair(const std::string& slug, const std::string& account, const json::Value& request) {
  const auto seat = request.integer("seat", 0, 7);
  const auto profile = request.str("profile");
  if (request.flag("confirmed") != true || !seat || !profile || profile->empty() || profile->size() > 63)
    return Answer::bad("badRequest", "Choose a player and confirm replacing their damaged key.");
  const auto name = slot(slug, *profile, account, "", int(*seat));
  const auto changed = Answer::bad("changed", "The saved player changed. Try again.");
  const auto busy = Answer::bad("busy", "Couldn't update this player. Try again.");
  if (damagedName_ != name || keys_.count(name)) return changed;
  auto lockName = name;
  std::replace(lockName.begin(), lockName.end(), '\\', '/');
  auto held = platform_.lock(lockName);
  if (!held) return busy;
  std::string kept;
  if (!platform_.readStored(name, loop_.now(), kept)) { wipe(kept); return busy; }
  const bool same = !kept.empty() && omcSha256(kept) == damagedDigest_;
  wipe(kept);
  if (!same) return changed;
  auto random = platform_.random(32);
  if (random.size() != 32) { wipe(random); return busy; }
  auto replacement = hex(reinterpret_cast<const uint8_t*>(random.data()), random.size());
  wipe(random);
  const bool saved = platform_.writeStored(name, loop_.now(), replacement);
  wipe(replacement);
  if (!saved) return busy;
  damagedName_.clear();
  damagedDigest_.clear();
  return Answer::good("{}");
}

void PlayerKeys::load(const std::string& name, std::function<void(std::shared_ptr<Key>)> done, bool create) {
  if (const auto it = keys_.find(name); it != keys_.end()) return done(it->second);
  std::string lockName = name;
  // Windows reserves backslashes in mutex names. Sharing a lock only serializes two unrelated keys.
  std::replace(lockName.begin(), lockName.end(), '\\', '/');
  auto held = platform_.lock(lockName);
  if (!held) {
    loop_.after(25, [this, alive = alive_, name, done, create] { if (*alive) load(name, done, create); });
    return;
  }
  // Read while holding the lock: a second process must adopt the seed the first just saved.
  if (damagedName_ == name) { damagedName_.clear(); damagedDigest_.clear(); }
  std::string kept;
  // Replay uploads are background work, never a reason to reopen a refused store.
  if (!platform_.readStored(name, loop_.now(), kept, !create)) { wipe(kept); return done(nullptr); }
  uint8_t seed[32]{};
  if (!unhex(kept, seed, sizeof seed)) {
    const bool missing = kept.empty();
    if (!missing && create && name.rfind(site_ + "/player/", 0) == 0) {
      damagedName_ = name;
      damagedDigest_ = omcSha256(kept);
    }
    wipe(kept);
    if (!create || !missing) { crypto_wipe(seed, sizeof seed); return done(nullptr); }
    std::string random = platform_.random(sizeof seed);
    if (random.size() != sizeof seed) { wipe(random); crypto_wipe(seed, sizeof seed); return done(nullptr); }
    std::copy(random.begin(), random.end(), seed);
    wipe(random);
    kept = hex(seed, sizeof seed);
    platform_.saveSecret(name, kept);
  }
  wipe(kept);
  auto key = std::make_shared<Key>();
  crypto_ed25519_key_pair(key->secret, key->publicKey, seed); // wipes seed
  keys_[name] = key;
  held.reset();
  done(key);
}

// The same seat-zero identity as playerSeat. Only the two tournament
// domains can be signed here. No seed or signing primitive crosses the ABI.
void PlayerKeys::cup(const std::string& slug, const std::string& profile, const std::string& account,
                     const std::string& testScope, std::function<void(std::string, CupSign)> done) {
  const auto name = testScope.empty() ? site_ + "/player/" + slug + "/" + profile + "/" + (account.empty() ? "guest" : account)
                                      : site_ + "/test-replay/" + testScope;
  load(name, [done](std::shared_ptr<Key> key) {
    if (!key) return done("", {});
    done(hex(key->publicKey,32), [key](bool reader, const std::string& canonical) {
      return key->sign((reader ? "omc tournament read1" : "omc tournament1") + omcSha256(canonical));
    });
  });
}

// A separate guest key per test scope. Only the replay uploader can ask for this signature.
// Never generate a replacement key on retry: it would not hold the original seat.
void PlayerKeys::testReplay(const std::string& scope, const std::string& receipt, const std::string& digest,
                            const std::string& name, std::function<void(std::string)> done) {
  const auto message = "yougame test replay1" + std::string(1, '\0') + scope + '\0' + receipt + '\0' + digest + '\0' + name;
  load(site_ + "/test-replay/" + scope, [message, done](std::shared_ptr<Key> key) {
    done(key ? key->sign(message) : "");
  }, false);
}

void PlayerKeys::seat(const std::string& slug, const json::Value& m, const std::string& account, Fetch fetch, Answered done,
                      int64_t wait, const std::string& testScope) {
  if (!valid(m) || (!testScope.empty() && !account.empty()))
    return done(Answer::bad("badRequest", "Expected a profile and a session public key."));
  const std::string profile = *m.str("profile"), session = *m.str("session");
  const auto alive = alive_;
  const auto seat = uint8_t(m.integer("seat", 0, 7).value_or(0));
  const auto name = slot(slug, profile, account, testScope, seat);
  load(name, [this, done, name, profile, seat, session, alive, account, fetch, wait, test = !testScope.empty()](std::shared_ptr<Key> key) {
    if (!key && name == damagedName_)
      return done(Answer::bad("damaged_player_key", "Your player key is damaged. Choose Replace player key."));
    if (!key) return done(Answer::bad("unavailable", "Couldn't read your player key. Try again."));
    auto finished = std::make_shared<bool>(false);
    const auto finish = [this, alive, finished, session, seat, profile, key, done, test] {
      if (!*alive || *finished) return;
      *finished = true;
      const int64_t notAfter = now() + 12 * 3600;
      uint8_t sessionKey[32];
      unhex(session, sessionKey, sizeof sessionKey);
      const auto message = omcDelegationBytes(profile, std::string(reinterpret_cast<char*>(sessionKey), 32), seat, notAfter);
      Object out;
      out.str("player", hex(key->publicKey, sizeof key->publicKey)).num("notAfter", notAfter).str("delegation", key->sign(message));
      if (test) out.flag("testReplaySeat", true);
      else if (key->until > now() + 86400) out.str("voucher", key->voucher);
      done(Answer::good(out.text()));
    };
    if (account.empty() || key->until > now() + 15 * 86400 || wait <= 0) return finish();
    // A voucher that still holds is used now and renewed behind it.
    const auto timer = loop_.after(key->until > now() + 86400 ? 0 : wait, finish);
    voucher(key, profile, account, fetch, false, [this, timer, finish] {
      loop_.cancel(timer);
      finish();
    });
  });
}

void PlayerKeys::voucher(std::shared_ptr<Key> key, const std::string& profile, const std::string& account, Fetch fetch, bool again, std::function<void()> done) {
  const int64_t time = now();
  std::string proof = "yougame voucher1" + site_.substr(site_.find("://") + 3);
  proof += '\0';
  proof += profile + '\0' + account + '\0' + std::to_string(time);
  const std::string player = hex(key->publicKey, sizeof key->publicKey);
  fetch(Object().str("profile", profile).str("player", player).num("time", time).str("proof", key->sign(proof)).text(), [this, key, profile, account, fetch, again, done, alive = alive_](HttpReply r) {
    if (!*alive) return;
    const auto v = json::parseLoose(r.body);
    if (!again && r.status == 400 && v && v->str("code").value_or("") == "clock") {
      if (const auto site = v->integer("time", 1, int64_t{1} << 40)) {
        skew_ += *site - now();
        return voucher(key, profile, account, fetch, true, done);
      }
    }
    if (r.status == 200 && v && v->flag("ok").value_or(false)) {
      const auto signedOne = v->str("voucher");
      const auto until = v->integer("until", now() + 86400, now() + 30 * 86400);
      if (signedOne && !signedOne->empty() && signedOne->size() <= 2048 && signedOne->size() % 2 == 0 &&
          signedOne->find_first_not_of("0123456789abcdefABCDEF") == std::string::npos && until) {
        key->voucher = *signedOne;
        key->until = *until;
      }
    }
    done();
  });
}
}  // namespace ygonline
