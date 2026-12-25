// All identities and grants are synthetic.
// Hex-encode the proposal's exact offer text for the queue.
// There is no repeat offer after welcome. Native hands the kit a v4 config.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "OmcKitGroup.h"
#include "profiles/BrawlOnlinePair.h"
#include "check.h"
#include "fields.h"
#include "omc/hash.h"
#include <fstream>
#include <picojson.h>

namespace
{
using Value = picojson::value;
using Bytes = std::vector<uint8_t>;

Bytes Decode(const Value& value)
{
  const auto& text = value.get<std::string>();
  CHECK(!text.empty() && text.size() % 2 == 0);
  constexpr std::string_view hex = "0123456789abcdef";
  Bytes bytes;
  for (size_t i = 0; i < text.size(); i += 2)
  {
    const auto a = hex.find(text[i]), b = hex.find(text[i + 1]);
    CHECK(a < 16 && b < 16);
    bytes.push_back(static_cast<uint8_t>(a * 16 + b));
  }
  return bytes;
}

template <size_t N>
void Copy(uint8_t (&out)[N], const Value& value)
{
  const auto bytes = Decode(value);
  CHECK(bytes.size() == N);
  std::copy(bytes.begin(), bytes.end(), out);
}
}

int main(int argc, char** argv)
{
  CHECK(argc == 2);
  std::ifstream file(argv[1]);
  Value fixture;
  CHECK(file && picojson::parse(fixture, file).empty());
  const auto& proposal = fixture.get("proposal");
  const auto& mesh = proposal.get("omc1");
  CHECK(proposal.get("type").to_str() == "proposal" && mesh.get("major").get<double>() == 1);
  const auto bytes = Decode(mesh.get("offer"));
  Value offer;
  CHECK(picojson::parse(offer, std::string(bytes.begin(), bytes.end())).empty());
  CHECK(offer.get("mode") == proposal.get("mode") && !offer.contains("release"));
  const auto mode = offer.get("mode").to_str();
  const auto pool = offer.get("pool").to_str();
  using namespace OmcKit::PPOM;
  const auto solo = Target(1, Online::Matchmaking::Mode::Twos, "KFQB", true);
  const auto paired = PairTarget(2, "KFQB", std::string(32, 'a'), std::string(64, 'b'));
  for (const auto& target : {solo, paired})
  {
    Value opts;
    CHECK(target.seats == 4 && picojson::parse(opts, target.target_json).empty());
    CHECK(opts.get("mode").to_str() == mode && opts.get("pool").to_str() == pool);
    CHECK(opts.contains("pair") == (target.generation == 2));
  }

  omc_config_v4 c{};
  c.mode = mode.c_str();
  Copy(c.issuer, fixture.get("issuer"));
  omc_sha256(bytes.data(), bytes.size(), c.commit_digest);
  const auto roster = Decode(mesh.get("roster")), policy = Decode(mesh.get("policy"));
  CHECK(roster.size() == 22 && policy.size() == 4);
  auto& r = c.roster;
  r.struct_size = sizeof r;
  r.n_peers = roster[0];
  r.n_ports = roster[1];
  std::copy_n(roster.begin() + 2, 4, r.port_mask);
  for (unsigned i = 0; i < 4; ++i)
  {
    const auto* row = roster.data() + 6 + 4 * i;
    r.ports[i] = {row[0], row[1], row[2], row[3]};
  }
  r.policy = {policy[0], policy[1], policy[2], policy[3]};
  uint8_t digest[32];
  CHECK(!omc_roster_hash_v4(&r, digest));
  CHECK(Decode(offer.get("rosterDigest")) == Bytes(digest, digest + 32));
  CHECK(mesh.get("peers") == offer.get("ids"));
  const auto& grants = fixture.get("go").get<picojson::array>();
  CHECK(grants.size() == 4);
  const auto ticket = Decode(grants.front().get("omc1").get("ticket"));
  omc_ticket t{};
  CHECK(ticket.size() > 69 && !omc_ticket_read(&t, ticket.data(), ticket.size()));
  CHECK(!omc_verify(c.issuer, "omc1 ticket", ticket.data(), ticket.size() - 69,
                    ticket.data() + ticket.size() - 64));
  CHECK(mode == t.mode && t.n_seats == 4 && t.not_after == offer.get("deadline").get<double>());
  const auto* next = ticket.data();
  size_t left = ticket.size();
  for (const int key : {1, 2, 3, 4, 5, 5, 5, 5, 6, 7, 8, 9, 15})
  {
    const uint8_t* field_bytes;
    uint32_t len;
    CHECK(next_field(&next, &left, &field_bytes, &len) == key);
    if (key == 7 || key == 8)
      CHECK(Bytes(field_bytes, field_bytes + len) == (key == 7 ? roster : policy));
    if (key == 9)
      CHECK(len == 32 && !std::memcmp(field_bytes, c.commit_digest, 32));
  }
  CHECK(!left);
  std::string tags[4];
  for (uint8_t i = 0; i < 4; ++i)
  {
    const auto& go = grants[i];
    const auto& grant = go.get("omc1");
    CHECK(go.get("type").to_str() == "go" && go.get("proposal") == proposal.get("id"));
    CHECK(go.get("room") == offer.get("room") && go.get("matchId") == offer.get("matchId"));
    CHECK(grant.get("revision") == offer.get("revision") && grant.get("major") == mesh.get("major"));
    CHECK(go.get("slot").get<double>() == i && grant.get("machine") == go.get("slot"));
    CHECK(Decode(grant.get("ticket")) == ticket && grant.get("pairs").get<picojson::array>().size() == 3);
    const auto& proof = fixture.get("proofs").get(i);
    const auto& peer = offer.get("peers").get(i);
    CHECK(peer.get("player") == mesh.get("peers").get(i) && peer.get("session") == proof.get("session"));
    CHECK(peer.get("playerKey") == proof.get("player") && t.seats[i].machine == i);
    CHECK(t.seats[i].team == r.ports[i].team_id && t.seats[i].seat == 0);
    omc_seat seat{};
    uint8_t session[32];
    Copy(session, proof.get("session"));
    Copy(seat.player, proof.get("player"));
    Copy(seat.delegation, proof.get("delegation"));
    seat.not_after = static_cast<uint64_t>(proof.get("notAfter").get<double>());
    CHECK(!std::memcmp(t.seats[i].player, seat.player, 32));
    CHECK(!omc_seat_check(&seat, t.profile, session, 0, 1800000000));
    c.local_peer = i;
    CHECK(OmcKit::detail::SharedGroup(c, mode, false));
    tags[i] = OmcKit::detail::PairTag(c);
  }
  CHECK(tags[0] == tags[1] && tags[2] == tags[3] && tags[0] != tags[2]);
  CHECK(!OmcKit::detail::SharedGroup(c, mode, true));
  r.policy.share_replay = 1;
  CHECK(!OmcKit::detail::SharedGroup(c, mode, false));
  for (const auto key : {"reports", "verdicts"})
    for (const auto& frame : fixture.get(key).get<picojson::array>())
    {
      CHECK(frame.get("room") == offer.get("room") && frame.get("rev") == offer.get("revision"));
      if (frame.contains("matchId"))
        CHECK(frame.get("matchId") == offer.get("matchId"));
    }
}
