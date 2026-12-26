#pragma once
#include "host.hpp"

namespace ygonline {
struct Clock : Loop {
  int64_t at = 1000;
  int64_t now() const override { return at; }
  int64_t skew = 0;  // how far this PC's own clock is off
  int64_t wall() const override { return 1'800'000'000'000 + at + skew; }
  void pass(int64_t ms) {
    for (turn(); ms > 0; ms -= 500) { at += 500; turn(); }
  }
};

struct Site : Platform {
  std::map<std::string, std::string> receiptFiles;
  ReplayJournalFile replayJournal(const std::string& key) override {
    auto it = receiptFiles.find(key);
    return {it == receiptFiles.end() ? "" : it->second, [this, key](const std::string& bytes) {
      if (bytes.empty()) receiptFiles.erase(key); else receiptFiles[key] = bytes;
      return true;
    }};
  }
  std::map<std::string, HttpReply> replies;  // by the part of the address after the host
  std::vector<HttpRequest> asked;
  std::map<std::string, std::string> secrets;
  std::vector<std::string> opened;
  bool browser = true;

  bool slow = false;  // keep the answers until answer()
  std::vector<std::function<void()>> later;
  void answer() {
    auto all = std::move(later);
    later.clear();
    for (auto& one : all) one();
  }

  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    if (r.url.find("/.well-known/omc/issuer.json") != std::string::npos)
      return done({200, Object().str("results", r.url.substr(0, r.url.find('/', 8)) + "/api/results").text()});
    asked.push_back(r);
    if (slow) {
      later.push_back([this, r, done] { slow = false; asked.pop_back(); http(r, done); slow = true; });
      return;
    }
    std::string path = r.url.substr(r.url.find('/', 8));
    path = path.substr(0, path.find('?'));
    if (path == "/oauth/token") path += r.body.find("refresh_token") == std::string::npos ? "#code" : "#refresh";
    done(replies.count(path) ? replies[path] : HttpReply{});
  }
  std::unique_ptr<Ws> connect(const std::string&, size_t, WsHandlers) override { return nullptr; }
  bool openBrowser(const std::string& url) override { opened.push_back(url); return browser; }
  std::string random(size_t n) override { return std::string(n, '\x5a'); }
  int reads = 0, saves = 0;
  bool unread = false;
  std::string loadSecret(const std::string& name) override { ++reads; return unread ? "" : secrets[name]; }
  bool secretUnread() const override { return unread; }
  bool failSave = false;
  bool saveSecret(const std::string& name, const std::string& value) override {
    ++saves;
    if (failSave && name.find("/launcher") == std::string::npos) return false;
    secrets[name] = value;
    return true;
  }
  std::map<std::string, std::weak_ptr<void>> held;
  std::shared_ptr<void> lock(const std::string& name) override {
    if (held[name].lock()) return nullptr;
    auto one = std::make_shared<int>(0);
    held[name] = one;
    return one;
  }
  std::string programSha256() override { return std::string(64, 'a'); }
  bool startLinks(Handles*, Handles*, std::function<void(std::string)>) override { return false; }
  void links(const std::string&) override {}
  void log(const std::string&) override {}
};

} // namespace ygonline
