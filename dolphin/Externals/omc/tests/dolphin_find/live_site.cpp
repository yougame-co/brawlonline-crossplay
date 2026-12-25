// The live sender goes to the address it was given and to no other, whatever the server there answers.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitLive.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace
{
// On this computer. Gives every request the same answer and counts the connections.
struct Server
{
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  int port = 0;
  std::string answer;
  std::atomic<int> connections{0};
  std::thread thread;

  explicit Server(std::string says) : answer(std::move(says))
  {
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof at;
    if (!bind(listener, reinterpret_cast<sockaddr*>(&at), size) && !listen(listener, 4) &&
        !getsockname(listener, reinterpret_cast<sockaddr*>(&at), &size))
      port = ntohs(at.sin_port);
    thread = std::thread([this] {
      for (int c; (c = accept(listener, nullptr, nullptr)) >= 0; close(c))
      {
        ++connections;
        std::string got;
        char block[4096];
        for (ssize_t n; got.find("\r\n\r\nbody") == got.npos && (n = recv(c, block, sizeof block, 0)) > 0;)
          got.append(block, static_cast<size_t>(n));
        send(c, answer.data(), answer.size(), 0);
      }
    });
  }
  ~Server()
  {
    shutdown(listener, SHUT_RDWR);
    close(listener);
    thread.join();
  }
  std::string Base() const { return "http://127.0.0.1:" + std::to_string(port); }
};
}  // namespace

int main()
{
  int bad = 0;
  const auto check = [&](bool ok, const char* what) {
    if (!ok)
      ++bad, std::printf("FAILED: %s\n", what);
  };
  const auto post = [](const std::string& base) {
    OmcKit::LiveTarget target;
    target.base = base;
    return OmcKit::PostLiveOver("http", target, "/x/frames", reinterpret_cast<const uint8_t*>("body"), 4);
  };
  const std::string end = "Content-Length: 0\r\nConnection: close\r\n\r\n";
  Server other("HTTP/1.1 200 OK\r\n" + end);
  check(other.port && post(other.Base()) == 200 && other.connections == 1, "the other server answers when asked itself");
  for (const char* status : {"301 Moved Permanently", "302 Found", "303 See Other", "307 Temporary Redirect",
                             "308 Permanent Redirect"})
  {
    Server ours(std::string("HTTP/1.1 ") + status + "\r\nLocation: " + other.Base() + "/x/frames\r\n" + end);
    check(ours.port && post(ours.Base()) == std::atoi(status), status);
    check(ours.connections == 1 && other.connections == 1, "a redirect is not followed");
  }
  std::printf(bad ? "live site: %d failed\n" : "live site: ok\n", bad);
  return bad != 0;
}
