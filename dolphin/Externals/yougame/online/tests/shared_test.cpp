#include "host_fixture.hpp"
#include "omc_sign.hpp"
#include <cassert>
#include <iostream>
using namespace ygonline;
namespace {
using V = json::Value;
const std::string origin = "https://staging.yougame.co";
const std::string match(32,'a'), cup = "omc-" + std::string(64,'c'), fingerprint(64,'f');
std::string binary(const std::string& data);
std::string hexBytes(const std::string& bytes) {
  std::string out;
  for (unsigned char c : bytes) { out += "0123456789abcdef"[c>>4]; out += "0123456789abcdef"[c&15]; }
  return out;
}
const OmcSession a(std::string(32,'a')), b(std::string(32,'b'));
const std::string bytes = char(1)+binary(char(5)+binary(a.publicKey())+char(6)+binary(b.publicKey()));
const std::string receipt = sha256Hex(bytes);
const std::string proof = R"({"kind":"complete","game":"toy","mode":"duel","match":")" + match +
  R"(","fingerprint":")" + fingerprint + "\"}";
struct Shared : Site {
  int reads = 0, lost = 0;
  unsigned char seed = 0;
  std::string random(size_t n) override { return std::string(n, ++seed); }
  bool reconcile = false;
  std::string created, nextPage;
  std::string archive = "/files", archiveBase;
  void http(HttpRequest q, std::function<void(HttpReply)> done) override {
    assert(q.bearer.empty() && q.url.find(origin + "/") == 0);
    if (q.url == origin + "/.well-known/omc/issuer.json") {
      ++reads;
      return done({200,Object().str("results",origin+"/log").str("live",origin+"/playing")
        .str("replays",archiveBase.empty() ? origin+archive : archiveBase).str("tournaments",origin+"/cups")
        .raw("version",R"({"major":1})").raw("pools",R"([{"id":0,"major":0,"minMinor":1,"minor":4}])").text()});
    }
    if (!nextPage.empty() && q.url.find("&mine=true&after=") != q.url.npos) {
      asked.push_back(std::move(q));
      return done({200,nextPage});
    }
    if (q.method == "POST" && q.url == origin+"/cups") {
      const auto post = json::parse(q.body);
      assert(post && post->get("record"));
      const auto& record = *post->get("record");
      created = *record.str("cup");
      if (reconcile) replies["/cups/"+created] = {200,Object().str("id",created).str("game","toy")
        .str("organizer",*record.str("key")).num("revision",1).num("agreement",0).num("minor",4).text()};
      asked.push_back(std::move(q));
      if (lost-- > 0) return done({});
      return done({200,Object().str("id",created).flag("ok",true).num("revision",1).text()});
    }
    if (q.method == "POST" && q.url == origin+"/cups/"+cup) {
      asked.push_back(std::move(q));
      return done({200,Object().str("id",cup).flag("ok",true).num("revision",4).text()});
    }
    Site::http(std::move(q),done);
  }
};
std::string binary(const std::string& data) {
  std::string s;
  for (int i = 3; i >= 0; --i) s += char(data.size() >> (i*8));
  return s + data;
}
}
int main() {
  Clock clock;
  Shared site;
  V answer;
  std::vector<V> pushes;
  Host host(clock,site,true,[&](const std::string& s) {
    const auto reply = json::parseLoose(s.substr(3));
    assert(reply);
    if (reply->get("push")) pushes.push_back(*reply->get("push"));
    else answer = *reply;
  });
  auto call = [&](const std::string& type, Object o = {}) {
    answer = {};
    host.line("yg " + o.num("id",13).str("type",type).text());
    assert(answer.integer("re",13,13));
    return answer.flag("ok") == true;
  };
  assert(call("hello",Object().str("game","toy")));
  assert(!call("replayList") && !site.reads);
  for (auto poison : {"../log","a/b","%2F","a?b","#","a\r\n","..","\\","a..b"}) {
    assert(!call("replayList",Object().str("scope","shared").str("game",poison)));
    assert(!call("replayRead",Object().str("replayId",std::string("shared:")+poison)));
  }
  for (const std::string poison : {"../x","%2F","?query","#frag","\\","a\r\n","..","x/y",
      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}) {
    for (auto type : {"tournamentsGet","tournamentsPlay","tournamentsJoin","tournamentsLeave","tournamentsCheckIn",
                      "tournamentsSpectate","tournamentsReplays","tournamentsCancel","tournamentsStart",
                      "tournamentsInvite","tournamentsUninvite","tournamentsReport","tournamentsSetResult"})
      assert(!call(type,Object().str("scope","shared").str("cup",poison)));
    for (auto type : {"tournamentsList","tournamentsMine"})
      assert(!call(type,Object().str("scope","shared").str("after",poison)));
    for (auto type : {"tournamentsReport","tournamentsSpectate","tournamentsSetResult"})
      assert(!call(type,Object().str("cup",cup).str("match",poison).str("receipt",receipt).num("winner",1).str("reason","forfeit")));
    assert(!call("tournamentsCreate",Object().str("scope","shared").str("mode",poison).str("fingerprint",fingerprint)));
    for (auto type : {"tournamentsInvite","tournamentsUninvite"})
      assert(!call(type,Object().str("cup",cup).str("user",poison)));
    assert(!call("liveList",Object().str("game","toy").str("mode",poison)));
    assert(!call("liveList",Object().str("game","toy").str("cup",poison)));
    assert(!call("replayList",Object().str("scope","shared").str("player",poison)));
  }
  for (const auto* draw : {"{}","null","[]","[1]"})
    assert(!call("tournamentsStart",Object().str("cup",cup).raw("draw",draw)));
  assert(!site.reads && site.asked.empty());
  site.replies["/files"] = {200,R"({"replays":[],"next":"2"})"};
  assert(call("replayList",Object().str("scope","shared").str("game","toy@0").str("cursor","5")));
  assert(site.asked.back().url == origin + "/files?game=toy%400&after=5");
  site.archive = "/moved";
  site.replies["/files"] = {410,""};
  site.replies["/moved"] = {200,R"({"replays":[],"next":null})"};
  assert(call("replayList",Object().str("scope","shared")) && site.reads == 2);
  // A real OMR0 layout (docs/OMR.md): magic, then HEAD and ENDS chunks, no padding.
  const auto file = std::string("OMR0") + "HEAD" + binary("contract=omc-0\nprofile=toy\nmode=duel\nfingerprint="+fingerprint+"\nbuild=shared\n") +
    "ENDS" + binary(std::string(8,'\0'));
  std::string other;
  auto envelope = [&](bool share, bool vote = false) {
    const auto manifest = Object().num("agreement",0).str("audience","public").num("bytes",file.size())
      .raw("declarations","[\""+fingerprint+"\",\""+fingerprint+"\"]").str("engineRelease","")
      .str("match",match).num("minor",4).str("receipt",receipt).flag("setupSafe",true)
      .str("sha256",sha256Hex(file)).raw("shareReplay",share ? "[true,true]" : "[true,false]").num("v",1).text();
    const auto message = "omc replay1"+omcSha256(manifest);
    other = hexBytes(b.sign(message));
    return Object().raw("manifest",manifest).raw("signatures","["+json::quote(hexBytes(a.sign(message)))+","+
      (vote ? "null" : json::quote(other))+"]");
  };
  const auto id = "shared:"+match, path = "/moved/"+match;
  site.replies[path] = {200,envelope(true).str("game","toy").str("mode","duel").str("format","omr").str("id",id).text()};
  site.replies["/log/receipts/"+receipt] = {200,Object().str("id",receipt).str("bytes",omcBase64(bytes)).raw("receipt",proof).text()};
  site.replies[path+"/body"] = {200,file};
  assert(call("replayRead",Object().str("replayId",id)) && site.reads == 2);
  assert(answer.get("result")->str("receipt") == omcBase64(bytes) && answer.get("result")->str("base64") == omcBase64(file));
  site.replies[path+"/body"] = {200,file+"!"};
  assert(!call("replayRead",Object().str("replayId",id)));
  const auto count = site.asked.size();
  host.archive(binary(envelope(false).text())+file);
  assert(site.asked.size() == count);
  const auto packet = binary(envelope(true).text())+file;
  host.archive(packet);
  assert(site.asked.size() == count+2 && site.asked.back().method == "POST" && site.asked.back().body == packet);
  assert(site.asked[count].url == origin+"/log/receipts/"+receipt);
  auto vote = binary(envelope(true,true).text());
  site.replies["/moved/votes"] = {200,std::string(128,'1')};
  host.archive(vote+file);
  assert(site.asked.size() == count+4 && site.asked.back().body == vote);
  site.replies["/moved/votes"] = {200,other};
  host.archive(vote+file);
  assert(site.asked.size() == count+7 && site.asked[count+5].body == vote && site.asked.back().body == packet);
  site.replies["/log/receipts"] = {201,"{}"};
  assert(call("matchReceipt",Object().str("receipt","abcd")) && site.asked.back().url == origin+"/log/receipts");
  assert(!call("liveWatch",Object().str("match","../evil")));
  assert(!call("liveWatch",Object().str("match",match).str("room","abc123")));
  assert(!call("liveList",Object().str("game","toy").str("after","%2f")));
  site.replies["/playing"] = {200,R"({"live":[],"next":null})"};
  assert(call("liveList",Object().str("game","toy").str("cup",cup).str("mode","duel").str("after",match)));
  assert(site.asked.back().url == origin+"/playing?game=toy&mode=duel&cup="+cup.substr(4)+"&after="+match);
  site.replies["/playing"] = {200,R"({"live":[{"manifest":{"game":"toy","audience":"invite"}}],"next":null})"};
  assert(!call("liveList",Object().str("game","toy")) && answer.str("code") == "badReply");
  assert(!call("tournamentsCreate",Object().str("cup",cup).str("mode","duel").str("fingerprint",fingerprint)));
  const auto watch = "/playing/"+match+"/watch";
  site.replies[watch] = {200,Object().str("room","olaaaaaaaaaa").str("ticket","test").str("watch","/watch/olaaaaaaaaaa")
    .str("url","https://rooms-staging.yougame.co").raw("player","null")
    .raw("listing","{\"manifest\":{\"audience\":\"public\",\"match\":\""+match+"\",\"cup\":\""+cup.substr(4)+"\"}}").text()};
  assert(call("liveWatch",Object().str("match",match)) && site.asked.back().method == "POST");
  assert(answer.get("result")->str("watch") == "/watch/olaaaaaaaaaa" && !answer.get("result")->get("listing"));
  assert(answer.get("result")->str("url") == "https://rooms-staging.yougame.co");
  auto& grant = site.replies[watch].body;
  grant.replace(grant.find("rooms-staging.yougame.co"),24,"rooms-staging.yougame.co.evil");
  assert(!call("liveWatch",Object().str("match",match)) && answer.str("code") == "badReply");
  const auto detail = "/cups/"+cup;
  const auto view = Object().str("id",cup).str("game","toy").str("mode","duel").num("revision",3)
    .num("agreement",0).num("minor",4).str("status","open").flag("checkInOpen",true)
    .str("startsAt","2027-01-15T08:03:00Z").raw("checkIn",R"({"minutes":5})")
    .raw("you",R"({"joined":true,"checkedIn":false})").raw("matches","[]").text();
  site.replies[detail] = {200,view};
  site.replies["/cups"] = {200,"{\"cups\":["+view+"],\"next\":null}"};
  assert(call("tournamentsMine",Object().str("scope","shared")));
  assert(site.asked.back().headers.at(0).first == "OMC-Reader" && pushes.size() == 1);
  clock.pass(15000);
  assert(pushes.size() == 1 && site.asked.back().url == origin+"/cups?game=toy&mine=true");
  assert(!call("tournamentsReport",Object().str("cup",cup).str("match","../escape").str("receipt",receipt)));
  assert(!call("tournamentsJoin",Object().str("cup",cup+"%2f").str("notice","1")));
  assert(!call("tournamentsJoin",Object().str("cup",cup)));
  for (auto [callName,action] : std::map<std::string,std::string>{
      {"tournamentsJoin","join"},{"tournamentsCheckIn","checkin"},{"tournamentsLeave","leave"}}) {
    Object request;
    request.str("cup",cup);
    if (action == "join") request.str("notice","1");
    assert(call(callName,request) && site.asked.back().url == origin+detail);
    auto signedAction = json::parse(site.asked.back().body);
    assert(signedAction && signedAction->str("signature")->size() == 128);
    const auto* record = signedAction->get("record");
    assert(record && record->str("action") == action && record->str("cup") == cup &&
      record->str("service") == origin+"/cups" && record->integer("revision",3,3));
    if (action == "join") assert(record->get("payload")->str("notice") == "1");
  }
  const auto report = detail+"/matches/1-0/reports";
  site.replies[report] = {200,Object().str("id",cup).flag("ok",true).num("revision",4).text()};
  auto submission = Object().str("cup",cup).str("match","1-0").str("receipt",receipt);
  assert(call("tournamentsReport",submission) && site.asked.back().url == origin+report);
  auto signedPost = json::parse(site.asked.back().body);
  assert(signedPost && signedPost->get("record")->str("action") == "report" &&
    signedPost->get("record")->integer("revision",3,3) && signedPost->str("signature")->size() == 128);
  const auto* evidence = signedPost->get("record")->get("payload");
  assert(evidence && evidence->str("match") == "1-0" && evidence->str("receipt") == receipt);
  assert(call("tournamentsReport",submission)); // repeated evidence keeps the server's first reply
  assert(call("playerSeat",Object().str("profile","toy").str("session",std::string(64,'1'))));
  assert(answer.get("result")->str("player") == signedPost->get("record")->str("key"));
  for (int i = 0; i < 3; ++i) {
    site.lost = i == 0 ? 1 : 2;
    site.reconcile = i == 2;
    const auto before = site.asked.size();
    const auto ok = call("tournamentsCreate",Object().str("scope","shared").str("game","toy")
      .str("mode","duel").str("fingerprint",fingerprint));
    assert(site.asked.at(before).body == site.asked.at(before+1).body);
    assert(site.asked.size() == before + (i == 0 ? 2 : 3));
    if (i == 1) assert(!ok && answer.str("code") == "unknown");
    else assert(ok && answer.get("result")->str("id") == site.created);
  }
  auto invited = view;
  invited.replace(invited.find("\"toy\""),5,"\"toy@1\"");
  site.replies[detail] = {200,invited};
  assert(call("tournamentsGet",Object().str("cup",cup).str("game","toy@1")));
  const auto invitedReader = json::parse(site.asked.back().headers.at(0).second);
  assert(call("tournamentsJoin",Object().str("cup",cup).str("notice","1")));
  const auto joined = json::parse(site.asked.back().body);
  assert(invitedReader && joined && invitedReader->str("key") == joined->get("record")->str("key"));
  assert(invitedReader->str("key") != signedPost->get("record")->str("key"));
  const auto cursor = "omc-"+std::string(64,'1');
  site.replies["/cups"] = {200,Object().raw("cups","[]").str("next",cursor).text()};
  site.nextPage = Object().raw("cups","["+invited+"]").str("next",cursor).text();
  assert(call("tournamentsMine",Object().str("scope","shared").str("game","toy@1").str("after",cursor)));
  const auto at = site.asked.size();
  clock.pass(31000);
  std::map<std::string,int> scans;
  for (auto i = at; i < site.asked.size(); ++i) ++scans[site.asked[i].url];
  for (const auto& game : {"toy","toy%401"}) {
    const auto first = origin+"/cups?game="+game+"&mine=true";
    assert(scans[first] >= 2 && scans[first] <= 3 && scans[first+"&after="+cursor] == scans[first]);
  }
  assert(pushes.size() == 2);
  for (auto base : {"https://staging.yougame.co.evil/archive","http://staging.yougame.co/archive",
                    "https://staging.yougame.co/../scores","https://staging.yougame.co/%2F"}) {
    Shared otherSite;
    otherSite.archiveBase = base;
    Host otherHost(clock,otherSite,true,[&](const std::string& s) { answer = *json::parseLoose(s.substr(3)); });
    otherHost.line(R"(yg {"type":"hello","id":1,"game":"toy"})");
    otherHost.line(R"(yg {"type":"replayList","scope":"shared","id":2})");
    assert(answer.str("code") == "notYet" && otherSite.reads == 1 && otherSite.asked.empty());
  }
  std::cout << "shared services passed\n";
}
