// WP-28a, the parts without V8: the redirect rules every Http transport follows (net/http_common.cpp), the durable
// file replace and localStorage's background writer (core/fs.cpp, store/local_storage.cpp), the OS random source.
#include "net/http.h"
#include "core/fs.h"
#include "core/random.h"
#include "store/local_storage.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <unistd.h>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

// The test is the transport: init only takes the allow-list (no pool, no network).
namespace host {
void Http::init(JavaVM*, Loop* loop, std::vector<std::string> allow) { loop_ = loop; allow_ = std::move(allow); }
void Http::cancelInflight() {}
}

static std::string readAll(const std::string& p) { std::ifstream f(p, std::ios::binary); std::stringstream ss; ss << f.rdbuf(); return ss.str(); }

static void redirects() {
  host::Loop loop; host::Http http; http.init(nullptr, &loop, {"https://api.example.com", "https://cdn.example.com/assets/"});
  std::string method = "POST"; bool body = true, dropAuth = false; host::HttpResponse out;
  // Same origin, 307: method and body kept, Authorization kept.
  CHECK(http.redirect(0, "https://api.example.com/a", "https://api.example.com/b", 307, method, body, dropAuth, out));
  CHECK(method == "POST" && body && !dropAuth);
  // 302 answering a POST: a GET without the body; cross-origin (allowed path): Authorization dropped from here on.
  CHECK(http.redirect(1, "https://api.example.com/a", "https://cdn.example.com/assets/x.bin", 302, method, body, dropAuth, out));
  CHECK(method == "GET" && !body && dropAuth);
  // Back on the first origin: Authorization stays dropped (Fetch removes it; nothing puts it back).
  CHECK(http.redirect(2, "https://api.example.com/a", "https://api.example.com/c", 301, method, body, dropAuth, out) && dropAuth);
  // 303 turns anything but GET/HEAD into a GET; 308 keeps a PUT.
  method = "PUT"; body = true; dropAuth = false;
  CHECK(http.redirect(0, "https://api.example.com/a", "https://api.example.com/b", 308, method, body, dropAuth, out) && method == "PUT" && body);
  CHECK(http.redirect(0, "https://api.example.com/a", "https://api.example.com/b", 303, method, body, dropAuth, out) && method == "GET" && !body);
  method = "HEAD"; CHECK(http.redirect(0, "https://api.example.com/a", "https://api.example.com/b", 303, method, body, dropAuth, out) && method == "HEAD");
  // A hop off the allow-list (another host, a lookalike host, a path outside the entry, http instead of https) stops the chain.
  for (const char* bad : {"https://evil.example.net/x", "https://api.example.com.evil.net/", "https://cdn.example.com/other", "http://api.example.com/b", "file:///etc/passwd", "javascript:alert(1)"}) {
    method = "GET"; out = host::HttpResponse{}; out.status = 302;
    CHECK(!http.redirect(0, "https://api.example.com/a", bad, 302, method, body, dropAuth, out));
    CHECK(!out.error.empty() && out.status == 0);
  }
  // At most kMaxRedirects hops: the 20th is followed, a 21st is not.
  method = "GET"; CHECK(http.redirect(host::Http::kMaxRedirects - 1, "https://api.example.com/a", "https://api.example.com/b", 302, method, body, dropAuth, out));
  CHECK(!http.redirect(host::Http::kMaxRedirects, "https://api.example.com/a", "https://api.example.com/b", 302, method, body, dropAuth, out) && out.error == "too many redirects");
  // Header names case-insensitively; only Authorization, only once dropped.
  CHECK(host::Http::sendsHeader("Authorization", false) && !host::Http::sendsHeader("Authorization", true) && !host::Http::sendsHeader("AUTHORIZATION", true));
  CHECK(host::Http::sendsHeader("X-Authorization", true) && host::Http::sendsHeader("Accept", true));
  // Origins: scheme, host (case-insensitive) and port, the default port filled in.
  CHECK(host::Http::sameOrigin("https://A.example.com/x", "https://a.example.com:443/y"));
  CHECK(!host::Http::sameOrigin("https://a.example.com", "http://a.example.com") && !host::Http::sameOrigin("https://a.example.com", "https://a.example.com:8443"));
}

static void durable(const std::string& dir) {
  std::string p = dir + "/file.json", err;
  CHECK(host::writeFileDurable(p, "one", &err)); CHECK(readAll(p) == "one");
  CHECK(host::writeFileDurable(p, std::string(1 << 20, 'x'), &err)); CHECK(readAll(p).size() == (1u << 20));
  std::ifstream tmp(p + ".tmp"); CHECK(!tmp);  // renamed away
  CHECK(!host::writeFileDurable(dir + "/no/such/dir/f", "x", &err) && !err.empty());
}

static void localStorage(const std::string& dir) {
  std::string p = dir + "/localStorage.json";
  {
    host::LocalStorage s; s.init(p);
    CHECK(s.set("a", "1")); s.tick(1000); s.tick(1100);   // not yet: 200 ms debounce
    CHECK(readAll(p).empty());
    s.tick(1300);                                           // handed to the writer thread
    for (int i = 0; i < 200 && readAll(p).empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(readAll(p).find("\"a\"") != std::string::npos);
    CHECK(s.set("b", "2")); s.flush();                       // synchronous, durable
    CHECK(readAll(p).find("\"b\"") != std::string::npos);
    CHECK(s.set("c", "3")); s.tick(2000); s.tick(2300); s.remove("c"); s.flush();  // a pending save, overtaken by flush
  }  // the writer joins here; whatever it still held is older than the flush and is skipped
  CHECK(readAll(p).find("\"c\"") == std::string::npos && readAll(p).find("\"b\"") != std::string::npos);
  host::LocalStorage again; again.init(p); std::string v; CHECK(again.get("a", v) && v == "1" && again.get("b", v) && v == "2" && !again.get("c", v));
}

static void randomSource() {
  unsigned char a[64] = {}, b[64] = {};
  CHECK(host::secureRandom(a, sizeof a) && host::secureRandom(b, sizeof b));
  CHECK(memcmp(a, b, sizeof a) != 0);
  int zero = 0; for (unsigned char c : a) zero += c == 0; CHECK(zero < 16);
  std::string big(65536, '\0'); CHECK(host::secureRandom(big.data(), big.size())); CHECK(big.find_first_not_of('\0') != std::string::npos);
  CHECK(host::secureRandom(nullptr, 0));
}

int main() {
  char tmpl[] = "/tmp/hardening_test.XXXXXX"; const char* dir = mkdtemp(tmpl); if (!dir) { perror("mkdtemp"); return 1; }
  redirects(); durable(dir); localStorage(dir); randomSource();
  std::string rm = std::string("rm -rf '") + dir + "'"; (void)system(rm.c_str());
  if (g_fail) { fprintf(stderr, "hardening_test: %d failed\n", g_fail); return 1; }
  puts("hardening_test ok"); return 0;
}
