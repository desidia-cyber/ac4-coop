// The co-op link against a hand-written partner: what it refuses, what it says about it, and that
// nothing it is sent makes it lose the real partner. Started by run_tests.py, one process per case
// (the module keeps its state for the life of the game):  net_test <case>
#include "runtime/game/coop_net.cpp"

#include <cstdarg>
#include <functional>
#include <initializer_list>

namespace cn = rt::game::coopnet;

// --- what coop_net.cpp needs from the rest of the runtime ----------------------------------------
namespace {
uint16_t t_epoch = 0;
bool t_linked = false;
size_t t_session_packets = 0;
}  // namespace
namespace rt {
Level log_level() { return Level::Warn; }
void log_write(Level, const char*, const std::string& msg) { std::printf("    log: %s\n", msg.c_str()); }
double log_time() { return double(GetTickCount64()) / 1000; }
namespace game {
bool coop_body_position(int, double*) { return false; }
namespace coopsession {
uint16_t epoch() { return t_epoch; }
bool linked_in_mission() { return t_linked; }
void on_packet(uint8_t, const uint8_t*, size_t) { ++t_session_packets; }
void frame() {}
}  // namespace coopsession
namespace coopsteam {
bool init(bool, uint64_t) { return false; }
void shutdown() {}
bool active() { return false; }
uint64_t peer_steam_id() { return 0; }
std::string status_label() { return {}; }
std::string last_error() { return "no Steam in this test"; }
bool send(const void*, size_t) { return false; }
void pump(const std::function<void(uint64_t, const uint8_t*, size_t)>&) {}
bool take_peer_changed() { return false; }
}  // namespace coopsteam
}  // namespace game
}  // namespace rt
namespace ac4 {
std::string strprintf(const char* f, ...) {
  char b[2048];
  va_list a;
  va_start(a, f);
  std::vsnprintf(b, sizeof b, f, a);
  va_end(a);
  return b;
}
}  // namespace ac4

namespace {
int failures = 0;
void check(bool ok, const char* what) {
  if (ok) return;
  ++failures;
  std::printf("  FAIL %s\n", what);
}
#define CHECK(x) check((x), #x)

void setenvs(const char* k, const std::string& v) { SetEnvironmentVariableA(k, v.empty() ? nullptr : v.c_str()); }

// The partner: a plain socket.
struct Partner {
  SOCKET s = INVALID_SOCKET;
  sockaddr_in to{};
  uint16_t seq = 0;
  uint64_t k0 = 0, k1 = 0;
  bool keyed = false;
  explicit Partner(unsigned port) {
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, reinterpret_cast<sockaddr*>(&any), sizeof any);
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(uint16_t(port));
  }
  unsigned port() const {
    sockaddr_in a{};
    int n = sizeof a;
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &n);
    return ntohs(a.sin_port);
  }
  void password(const std::string& p) {
    const auto* b = reinterpret_cast<const uint8_t*>(p.data());
    k0 = rt::game::coopmac::siphash24(0x4143342d434f4f50ull, 0x6b65792d68616c66ull, b, p.size());
    k1 = rt::game::coopmac::siphash24(0x6b65792d68616c66ull, 0x4143342d434f4f50ull, b, p.size());
    keyed = true;
  }
  void raw(const void* p, size_t n) { sendto(s, static_cast<const char*>(p), int(n), 0, reinterpret_cast<sockaddr*>(&to), sizeof to); }
  void send(uint8_t type, const void* payload, size_t len, uint8_t version = kVersion) {
    std::vector<uint8_t> b(kHeader + len);
    Header h{};
    std::memcpy(h.magic, kMagic, 4);
    h.version = version;
    h.type = type;
    h.seq = ++seq;
    std::memcpy(b.data(), &h, kHeader);
    std::memcpy(b.data() + kHeader, payload, len);
    if (keyed) {
      const uint64_t tag = rt::game::coopmac::siphash24(k0, k1, b.data(), b.size());
      b.insert(b.end(), reinterpret_cast<const uint8_t*>(&tag), reinterpret_cast<const uint8_t*>(&tag) + 8);
    }
    raw(b.data(), b.size());
  }
  void pad(uint16_t buttons, uint16_t edge_seq = 0, uint16_t edge = 0, uint16_t ack = 0, uint8_t version = kVersion) {
    PadPacket p{};
    p.buttons = buttons;
    p.lx = p.ly = p.rx = p.ry = 128;
    p.edge_seq = edge_seq;
    p.edge_buttons = edge;
    p.edge_ack = ack;
    send(kTypePad, &p, sizeof p, version);
  }
  void transform(float x, int16_t epoch) {
    TransformPacket t{};
    t.mission_tag = epoch;
    t.position[0] = x;
    t.ap = 20000;
    t.apmax = 40000;
    send(kTypeTransform, &t, sizeof t);
  }
  bool receive(std::vector<uint8_t>* out) {
    fd_set f;
    FD_ZERO(&f);
    FD_SET(s, &f);
    timeval tv{0, 200000};
    if (select(0, &f, nullptr, nullptr, &tv) <= 0) return false;
    out->resize(2000);
    const int n = recv(s, reinterpret_cast<char*>(out->data()), 2000, 0);
    out->resize(n > 0 ? size_t(n) : 0);
    return n > 0;
  }
};

constexpr unsigned kPort = 27931;
void pump() {
  Sleep(15);
  cn::pump();
}
bool start_host(const std::string& key = {}, const std::string& port = std::to_string(kPort)) {
  setenvs("AC4_COOP_HOST", port);
  setenvs("AC4_COOP_KEY", key);
  return cn::init();
}
bool start_join(const std::string& to) {
  setenvs("AC4_COOP_JOIN", to);
  return cn::init();
}
void refused_join(const std::string& to, const char* expected) {
  CHECK(!start_join(to));
  CHECK(cn::wanted());
  if (cn::init_error().find(expected) == std::string::npos) check(false, cn::init_error().c_str());
}

struct Case {
  const char* name;
  std::function<void()> run;
};
const std::initializer_list<Case> kCases = {
    {"nothing asked for", [] {
       CHECK(!cn::init());
       CHECK(!cn::wanted());
       CHECK(cn::init_error().empty());
     }},
    {"join by name", [] {
       CHECK(start_join(" localhost:4321 "));
       CHECK(cn::role_join());
       CHECK(g_join_name == "127.0.0.1:4321");
     }},
    {"join, default port", [] { CHECK(start_join("10.1.2.3")); CHECK(g_join_name == "10.1.2.3:7777"); }},
    {"join, bad port", [] { refused_join("10.1.2.3:99999", "not a port number"); }},
    {"join, port with letters", [] { refused_join("10.1.2.3:77x7", "not a port number"); }},
    {"join, IPv6", [] { refused_join("fe80::1", "IPv6"); }},
    {"join, only a port", [] { refused_join(":7777", "no host address"); }},
    {"join, unknown name", [] { refused_join("no-such-host.invalid", "was not found"); }},
    {"host, bad port", [] { CHECK(!start_host({}, "abc")); CHECK(cn::init_error().find("not a port") != std::string::npos); }},
    {"host, port taken", [] {
       SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
       sockaddr_in a{};
       a.sin_family = AF_INET;
       a.sin_port = htons(kPort);
       CHECK(bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
       CHECK(!start_host());
       CHECK(cn::init_error().find("already in use") != std::string::npos);
     }},
    {"host, password too long", [] { CHECK(!start_host(std::string(200, 'x'))); CHECK(cn::init_error().find("password") != std::string::npos); }},
    {"a partner of another version", [] {
       CHECK(start_host());
       Partner p(kPort);
       p.pad(0, 0, 0, 0, 2);
       pump();
       CHECK(!cn::peer_present());
       CHECK(cn::link_problem().find("version (v2, here v3)") != std::string::npos);
     }},
    {"a partner with a password, none here", [] {
       CHECK(start_host());
       Partner p(kPort);
       p.password("secret");
       p.pad(1);
       p.transform(1, 0);
       pump();
       CHECK(!cn::peer_present());
       CHECK(cn::link_problem().find("passwords differ") != std::string::npos);
     }},
    {"a partner without the password", [] {
       CHECK(start_host("secret"));
       Partner p(kPort);
       p.pad(1);
       pump();
       CHECK(!cn::peer_present());
       CHECK(cn::link_problem().find("passwords differ") != std::string::npos);
       p.password("wrong");
       p.pad(1);
       pump();
       CHECK(!cn::peer_present());
       p.password("secret");
       p.pad(1);
       pump();
       CHECK(cn::peer_present());
       CHECK(cn::link_problem().empty());
     }},
    {"junk in front of good packets", [] {
       CHECK(start_host());
       Partner p(kPort);
       std::vector<uint8_t> big(4000, 0x41);
       p.raw(big.data(), big.size());  // longer than the receive buffer
       p.raw("x", 1);
       p.raw("", 0);
       p.raw("AC4C", 4);
       p.raw("NOPE0000000000", 14);
       p.send(kTypePad, "abc", 3);
       p.send(kTypeSnapshot, "abc", 3);
       p.send(99, "abc", 3);
       p.pad(1);
       pump();
       CHECK(cn::peer_present());
     }},
    {"a stranger does not take the partner's place", [] {
       CHECK(start_host());
       Partner p(kPort), q(kPort);
       t_epoch = 5;
       t_linked = true;
       p.pad(1);
       pump();
       q.pad(2);
       p.pad(4);
       q.pad(8);
       pump();
       cn::PadState s;
       CHECK(cn::remote_pad(&s, true));
       CHECK(s.buttons == 4);
     }},
    {"the join listens to its host only", [] {
       Partner host(0), other(0);
       CHECK(start_join("127.0.0.1:" + std::to_string(host.port())));
       cn::frame({});
       std::vector<uint8_t> got;
       CHECK(host.receive(&got));
       sockaddr_in me{};
       int n = sizeof me;
       getsockname(g_sock, reinterpret_cast<sockaddr*>(&me), &n);
       host.to.sin_port = other.to.sin_port = me.sin_port;
       other.pad(1, 0, 0, 0, 2);
       pump();
       CHECK(!cn::peer_present());
       CHECK(cn::link_problem().empty());  // a stranger's version is nobody's problem
       host.pad(1);
       pump();
       CHECK(cn::peer_present());
     }},
    {"the host is not up yet", [] {
       unsigned port;
       { Partner gone(0); port = gone.port(); closesocket(gone.s); }
       CHECK(start_join("127.0.0.1:" + std::to_string(port)));
       cn::frame({});
       const uint64_t before = g_bad.load();  // (reading a socket that has not sent anything yet is an error)
       for (int i = 0; i < 5; ++i) { cn::frame({}); pump(); }
       CHECK(g_bad.load() == before);  // no "port unreachable" errors
       g_started_ms = now_ms() - 21000;
       CHECK(cn::link_problem().find("no answer from 127.0.0.1") != std::string::npos);
     }},
    {"packets out of order", [] {
       CHECK(start_host());
       Partner p(kPort);
       t_epoch = 5;
       t_linked = true;
       p.seq = 40000;  // running for a while
       p.pad(1);
       pump();
       p.seq = 39000;
       p.pad(2);
       p.seq = 65535;  // the next one is number 0
       p.pad(4);
       pump();
       cn::PadState s;
       CHECK(cn::remote_pad(&s, false));
       CHECK(s.buttons == 4);
       CHECK(g_dropped.load() == 1);
     }},
    {"a tap is seen once, and one ack of a previous run changes nothing", [] {
       CHECK(start_host());
       Partner p(kPort);
       t_epoch = 5;
       t_linked = true;
       p.pad(0, 1, 0x40, 500);
       pump();
       cn::PadState s;
       CHECK(cn::remote_pad(&s, false) && (s.buttons & 0x40));
       CHECK(cn::remote_pad(&s, true) && (s.buttons & 0x40));
       CHECK(cn::remote_pad(&s, true) && (s.buttons & 0x40));
       CHECK(cn::remote_pad(&s, true) && !(s.buttons & 0x40));
       p.pad(0, 1, 0x40, 500);  // the same tap again
       pump();
       CHECK(cn::remote_pad(&s, true) && !(s.buttons & 0x40));
       cn::note_local_sim_tick();
       cn::PadState mine;
       mine.buttons = 0x10;
       cn::set_local_pad(mine);
       cn::frame({});
       CHECK(g_tx_edges.size() == 1);
       p.pad(0, 1, 0x40, 500);  // acknowledges a tap this run never sent
       pump();
       CHECK(g_tx_edges.size() == 1);
       p.pad(0, 1, 0x40, 1);
       pump();
       CHECK(g_tx_edges.empty());
     }},
    {"bad numbers never reach the AC", [] {
       CHECK(start_host());
       Partner p(kPort);
       t_epoch = 5;
       t_linked = true;
       p.transform(12, 5);
       pump();
       cn::Transform t;
       CHECK(cn::remote_transform(&t) && t.position[0] == 12);
       p.transform(NAN, 5);
       p.transform(INFINITY, 5);
       pump();
       CHECK(cn::remote_transform(&t) && t.position[0] == 12);
       TransformPacket w{};
       w.mission_tag = 5;
       w.ap = w.apmax = w.peer_pa = w.peer_pamax = w.peer_en = w.peer_enmax = NAN;
       p.send(kTypeTransform, &w, sizeof w);
       pump();
       float a, b;
       bool r;
       CHECK(!cn::peer_ap(&a, &b));
       CHECK(!cn::peer_pa(&a, &b));
       CHECK(!cn::peer_en(&a, &b, &r));
       p.transform(13, 6);  // another mission
       pump();
       CHECK(!cn::remote_transform(&t));
     }},
    {"a snapshot that claims more than it holds", [] {
       CHECK(start_host());
       Partner p(kPort);
       t_epoch = 5;
       t_linked = true;
       std::vector<uint8_t> b(sizeof(SnapshotPayload) + sizeof(SnapshotRecordWire) + 7);
       SnapshotPayload sp{};
       sp.count = 60000;
       sp.epoch = 5;
       sp.counter = 1;
       std::memcpy(b.data(), &sp, sizeof sp);
       p.send(kTypeSnapshot, b.data(), b.size());
       pump();
       cn::SnapshotRecord out[4];
       uint32_t c = 0;
       CHECK(cn::take_snapshot(out, 4, &c) == 1);
     }},
    {"a burst while the game was busy", [] {
       CHECK(start_host());
       Partner p(kPort);
       p.pad(1);
       pump();
       std::vector<uint8_t> b(1150);
       for (int i = 0; i < 300; ++i) p.send(4, b.data(), b.size());
       Sleep(50);
       for (int i = 0; i < 5; ++i) cn::pump();
       CHECK(t_session_packets == 300);
     }},
};
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("%zu\n", kCases.size());
    return 0;
  }
  const Case& c = kCases.begin()[std::atoi(argv[1])];
  for (const char* k : {"AC4_COOP_HOST", "AC4_COOP_JOIN", "AC4_COOP_KEY", "AC4_COOP_STEAM_HOST", "AC4_COOP_STEAM_JOIN",
                        "AC4_COOP_SIM_LATENCY_MS", "AC4_COOP_SIM_JITTER_MS"})
    SetEnvironmentVariableA(k, nullptr);
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  c.run();
  std::printf("net: %-66s %s\n", c.name, failures ? "FAIL" : "ok");
  return failures != 0;
}
