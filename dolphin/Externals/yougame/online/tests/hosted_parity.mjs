// Exercise the real Rooms vote checks, ticket encoder and final-report state
// machine against the native fixture. No network, real identities or storage.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { GameLobby, freshGameLobby } from "../../../../rooms/src/game-lobby.ts";
import { acceptsOffer, rosterBytes, ticketFields } from "../../../../rooms/src/omc1.ts";
import { socketMessage } from "../../../../rooms/src/socket-safety.ts";
import { verifyOmc1 } from "../../../../web/src/lib/omc1-receipt.ts";

const [fixture, ...wire] = execFileSync(process.argv[2], ["--hosted"], { encoding: "utf8" }).trim().split("\n").map(JSON.parse);
const votes = wire.filter(msg => msg.t === "ready"), reports = wire.filter(msg => msg.type === "matchReceipt");
assert.equal(votes.length, 4);
assert.equal(reports.length, 4);
const encoded = votes[0].offer, payload = Buffer.from(encoded, "base64");
const data = JSON.parse(payload), { peers, ids, declaration, matchId, revision, issuer, deadline, claim, code } = data;
const roster = rosterBytes([1, 2, 4, 8], data.rows);
const offer = { matchId, revision, host: ids[0], claim, deadline, peers, roster, payload, encoded, accepted: [] };
Date.now = () => 1800000001000; // Same virtual clock as host_fixture.hpp.
for (const [i, vote] of votes.entries()) {
  assert.ok(vote.offer === encoded && vote.claim === claim && vote.revision === revision);
  const accepted = await acceptsOffer(offer, declaration, ids[i], vote.identity);
  assert.ok(accepted);
  offer.accepted.push(accepted);
}
const hash = bytes => createHash("sha256").update(bytes).digest();
const publicKey = Buffer.from(fixture.issuer, "hex"), keyId = hash(publicKey).subarray(0, 8);
const expected = await ticketFields(issuer, keyId, Buffer.alloc(16, 5), declaration, offer, peers.map(p => [p.playerKey]));
const proofs = [];
for (const report of reports) {
  const msg = socketMessage({}, JSON.stringify(report), true);
  assert.ok(msg.t === "matchReceipt" && msg.room === code && msg.rev === revision && msg.matchId === matchId);
  const proof = await verifyOmc1(Buffer.from(msg.receipt, "base64"), { issuer, publicKey, id: keyId.toString("hex") });
  assert.equal(proof.commitment, hash(payload).toString("hex"));
  assert.deepEqual(proof.sessions, peers.map(p => p.session));
  assert.ok(proof.peers.every((p, i) => p.fingerprint === peers[i].fingerprint));
  const body = Buffer.from(proof.body), offset = body.indexOf(expected);
  assert.ok(offset >= 0);
  const ticket = body.subarray(offset, offset + expected.length + 5 + 64); // fields 1–9 plus signature field
  assert.equal(hash(ticket).toString("hex"), proof.ticket);
  offer.ticket = ticket.toString("base64");
  proofs.push({ match: proof.receipt.match, digest: proof.receipt.id, receipt: Buffer.from(proof.body).toString("hex"),
    places: proof.receipt.result.ports.map(({ port, placement }) => ({ port, placement })), subjects: [] });
}

for (const drop of [false, true]) {
  const state = freshGameLobby(), results = [];
  state.revision = revision;
  state.participants = ids.map((id, slot) => ({ id, connectionId: id, slot, localIndex: 0, name: id, user: null }));
  const noop = () => {};
  const lobby = new GameLobby({
    state, omc1: { admission: declaration, peers, offer: { ...offer, pairSecrets: Array(6).fill({}) } },
    config: { version: 1, minPlayers: 4, maxLocalPlayers: 1, compatibility: data.compatibility },
    game: "fixture", code, queue: "private", mode: data.mode,
    host: () => ids[0], players: () => state.participants, round: () => 1, size: 4,
    started: noop, save: noop, alarm: noop, broadcast: noop, finished: noop, changed: noop,
    callback: body => { results.push(body); return {}; },
  });
  assert.equal(await lobby.command(ids[0], { t: "begin", revision }), null);
  assert.equal(state.match.id, matchId);
  if (drop) {
    const msg = socketMessage({}, JSON.stringify(fixture.drop), true);
    assert.ok(msg.t === "matchVoid" && msg.matchId === matchId && msg.rev === revision);
    await lobby.matchVoid(ids[2], msg);
    await lobby.matchVoid(ids[1], msg);
  } else {
    for (const [i, proof] of proofs.entries()) {
      assert.equal(results.length, 0);
      await lobby.matchReceipt(ids[i], reports[i].matchId, proof, Date.now());
    }
  }
  assert.equal(results.length, 1);
  assert.equal(results[0].match_id, matchId);
  assert.equal(results[0].omc1.revision, revision);
  assert.equal(results[0].disposition, drop ? "void" : "completed");
  assert.equal(state.match, null);
  assert.equal(state.revision, revision + 1);
}
console.log("Native hosted OMC1 votes, signed proofs and both Rooms outcomes agree");
