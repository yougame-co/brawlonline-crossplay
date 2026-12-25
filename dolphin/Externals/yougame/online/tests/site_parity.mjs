// Use the actual page handlers against the same fake responses as the C++ host.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { playerRoute, gameRoute } from "../../../../web/src/lib/key-scopes.ts";
import { cupSdkRequest } from "../../../../web/src/lib/tournament-game-client.ts";
import { liveWatchTicket } from "../../../../web/src/lib/live-watch-ticket.ts";

const rows = execFileSync(process.argv[2], ["--compare"], { encoding: "utf8" }).trim().split("\n").map(line => JSON.parse(line));
assert.equal(new Set(rows.map(r => r.type)).size, 20);
let compared = 0;
for (const { type, fields, method, path, body, response, result } of rows) {
  const pathname = path.split("?")[0];
  assert.ok(playerRoute(method, pathname) && gameRoute(method, pathname), type);
  if (!type.startsWith("tournaments") && type !== "liveWatch") continue;
  compared++;
  const fake = async (url, init = {}) => {
    assert.equal(url, path);
    assert.equal(init.method ?? "GET", method);
    assert.deepEqual(init.body ? JSON.parse(init.body) : null, body ? JSON.parse(body) : null);
    return Response.json(response);
  };
  const page = type === "liveWatch" ? await liveWatchTicket("sumo", fields.room, fake)
    : await cupSdkRequest(type, fields, "sumo", fake);
  assert.deepEqual(result, page, type);
}
assert.equal(compared, 8);
console.log("All 20 calls in game scope, native and page replies agree for eight calls");
