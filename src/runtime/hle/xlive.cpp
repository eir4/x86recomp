// xlive.dll (Games for Windows - LIVE) for 32-bit guests, answering as a
// PC with one local, offline profile: user 0 is signed in locally (no
// LIVE), there is no LIVE matchmaking and no marketplace content. System
// link (LAN) sessions work, also beyond one network: see "System link".
// Achievement writes are discarded and enumerations stay empty unless a
// port installs a handler (runtime/achievements.h). Exports are by ordinal
// only. The behaviour follows xliveless (ThirteenAG's Ultimate-ASI-Loader,
// MIT), the stand-in the
// community uses for GTA IV and other GFWL games: the same fake XUID, so
// save folders keyed by it match, and the same notification sequence after
// a listener is created.
//
// Title-specific profile settings (XPROFILE_TITLE_SPECIFIC1..3, where games
// keep their options) persist in DataDir()/xlive/Title<n>.dat as
// {uint32 size, bytes}, the xliveless layout.
//
// Asynchronous calls complete at once: the XOVERLAPPED is filled, its event
// set, and ERROR_IO_PENDING returned, as from a real completed request.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "runtime/achievements.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/kernel32_state.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

namespace recomp::hle {
namespace {

constexpr const char* kDll = "xlive.dll";

constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorNoMoreFiles = 18;
constexpr uint32_t kErrorIoPending = 997;
constexpr uint32_t kErrorFunctionFailed = 1627;
constexpr uint32_t kErrorNoSuchUser = 1317;
constexpr uint32_t kErrorNotFound = 1168;
inline uint32_t HresultFromWin32(uint32_t e) { return e ? 0x80070000u | (e & 0xFFFF) : 0; }

constexpr uint64_t kXuid = 0xEE000000DEADC0DEull;  // xliveless's fake XUID
constexpr const char* kUserName = "Player";

// Notification ids: XNID(version, area, index).
constexpr uint32_t Xnid(uint32_t version, uint32_t area, uint32_t index) {
  return area << 25 | version << 16 | index;
}
constexpr uint32_t kAreaSystem = 0, kAreaLive = 1;
constexpr uint32_t kXnSysUi = Xnid(0, kAreaSystem, 0x09);
constexpr uint32_t kXnSysSigninChanged = Xnid(0, kAreaSystem, 0x0A);
constexpr uint32_t kXnSysStorageDevicesChanged = Xnid(0, kAreaSystem, 0x0B);
constexpr uint32_t kXnSysProfileSettingChanged = Xnid(0, kAreaSystem, 0x0E);
constexpr uint32_t kXnSysInputDevicesChanged = Xnid(0, kAreaSystem, 0x12);
constexpr uint32_t kXnSysInputDeviceConfigChanged = Xnid(1, kAreaSystem, 0x13);
constexpr uint32_t kXnLiveConnectionChanged = Xnid(0, kAreaLive, 0x01);
constexpr uint32_t kXnLiveContentInstalled = Xnid(0, kAreaLive, 0x07);
constexpr uint32_t kXnLiveMembershipPurchased = Xnid(0, kAreaLive, 0x08);

std::mutex g_mu;

// ---- XOVERLAPPED ------------------------------------------------------------
// { InternalLow (result), InternalHigh (count), InternalContext, hEvent,
//   pCompletionRoutine, dwCompletionContext, dwExtendedError }

uint32_t Complete(gaddr ov, uint32_t result, uint32_t count = 0) {
  Wr32(ov + 0, result);
  Wr32(ov + 4, count);
  Wr32(ov + 24, result);
  if (Rd32(ov + 16)) WarnF("xlive: XOVERLAPPED completion routine ignored\n");
  if (uint32_t ev = Rd32(ov + 12)) SignalEventHandle(ev, false);
  return kErrorIoPending;
}

// A synchronous result, or the same result through `ov` when given.
uint32_t Finish(gaddr ov, uint32_t result, uint32_t count = 0) {
  return ov ? Complete(ov, result, count) : result;
}

// A dummy handle the guest may close with XCloseHandle / CloseHandle.
uint32_t DummyHandle() { return NewEventHandle(true, false); }

// ---- notifications ----------------------------------------------------------

struct Listener {
  uint32_t areas;
  std::deque<std::pair<uint32_t, uint32_t>> queue;  // {id, param}
};
std::map<uint32_t, Listener> g_listeners;  // by event handle

// XUserCreateAchievementEnumerator handles, so XEnumerate can tell them
// from the empty friends and stats enumerations. One shot: the second
// call returns no more items, as XEnumerate does.
struct AchEnum {
  uint32_t start = 0;
  uint32_t count = 0;
  bool used = false;
};
std::map<uint32_t, AchEnum> g_ach_enums;

// UTF-16LE into the guest, one code unit per byte of `text`, including the
// null. `cap` is characters, not counting the null. Returns the bytes written.
uint32_t WriteWide(gaddr at, const std::string& text, uint32_t cap) {
  const uint32_t n = std::min<uint32_t>(uint32_t(text.size()), cap);
  for (uint32_t i = 0; i < n; i++) Wr16(at + i * 2, uint8_t(text[i]));
  Wr16(at + n * 2, 0);
  return (n + 1) * 2;
}

// FILETIME: 100 ns ticks since 1601-01-01. 11644473600 seconds from then to 1970.
void UnixToFileTime(int64_t unix_sec, uint32_t* low, uint32_t* high) {
  if (unix_sec < 0) unix_sec = 0;
  const uint64_t ticks = (uint64_t(unix_sec) + 11644473600ull) * 10000000ull;
  *low = uint32_t(ticks);
  *high = uint32_t(ticks >> 32);
}

// Installed handler. Off until a port sets one whose enabled() returns true.
AchievementHandler AchHandler() { return ::recomp::AchievementHandlerSnapshot(); }

bool AchEnabled(const AchievementHandler& h) { return h.enabled && h.enabled(); }

bool AchWrites(const AchievementHandler& h) { return AchEnabled(h) && h.record_unlock; }

bool AchEnums(const AchievementHandler& h) {
  return AchWrites(h) && h.current_unlocked && h.enum_buffer_bytes && h.enum_label_chars &&
         h.enum_description_chars;
}

bool Matches(uint32_t areas, uint32_t id) { return areas & (1u << ((id >> 25) & 0x3F)); }

// ---- profile settings -------------------------------------------------------

std::string TitleSettingPath(uint32_t setting_id) {
  const uint32_t id = setting_id & 0x3FFF;
  if (id < 0x3FFD) return std::string();
  std::string dir = DataDir() + "/xlive";
  MakeDirs(dir);
  return dir + "/Title" + std::to_string(0x3FFF - id + 1) + ".dat";
}

// ---- protected PBuffers: {magic, size, data...} on the process heap ---------

constexpr uint32_t kPBufferMagic = 0xDEADC0DE;
bool PBufferRange(gaddr b, uint32_t off, uint32_t len) {
  return b && Rd32(b) == kPBufferMagic && uint64_t(off) + len <= Rd32(b + 4);
}

// The IXHV2Engine (voice chat) object: its methods are thunks named
// "IXHV2Engine::#<slot>", fatal and named if a game calls one.
gaddr VoiceEngine() {
  static gaddr o = [] {
    constexpr int kSlots = 32;
    gaddr vt = HeapAllocProcess(4 * kSlots, true);
    for (int i = 0; i < kSlots; i++)
      Wr32(vt + 4 * i, ThunkFor(kDll, "IXHV2Engine::#" + std::to_string(i)));
    gaddr obj = HeapAllocProcess(8, true);
    Wr32(obj, vt);
    return obj;
  }();
  return o;
}

}  // namespace

// ---- Winsock (#1-#39) ---------------------------------------------------------
// The X* socket calls are Winsock's with the same arguments: handed to the
// ws2_32 handlers. GFWL's VDP protocol (254) is plain UDP here (no
// encryption, no voice payload split).

namespace {
uint64_t Ws2(Ctx& c, const char* name, int nargs) {
  uint64_t a[6] = {};
  for (int i = 0; i < nargs; i++) a[i] = Arg(c, i);
  const gaddr fn = ThunkFor("ws2_32.dll", name);
  switch (nargs) {
    case 0: return CallGuest(c, fn, {});
    case 1: return CallGuest(c, fn, {a[0]});
    case 2: return CallGuest(c, fn, {a[0], a[1]});
    case 3: return CallGuest(c, fn, {a[0], a[1], a[2]});
    case 4: return CallGuest(c, fn, {a[0], a[1], a[2], a[3]});
    case 5: return CallGuest(c, fn, {a[0], a[1], a[2], a[3], a[4]});
    default: return CallGuest(c, fn, {a[0], a[1], a[2], a[3], a[4], a[5]});
  }
}
}  // namespace

// ---- System link (LAN play) ---------------------------------------------------
//
// GFWL games find LAN sessions themselves: a client broadcasts on the
// title's system-link port and the host answers with its XSESSION_INFO
// (session id, host XNADDR, key). Game traffic then goes over a VDP socket
// to the address XNetXnAddrToInAddr gives for the host's XNADDR, after an
// XNetQosLookup of the host.
//
// Here an XNADDR carries this machine's addresses and the real UDP port of
// its VDP socket. XNetXnAddrToInAddr hands the game a stand-in address
// (10.250.x.y) for each (address, port) peer, as XNet's secure addresses
// do; VDP sends to a stand-in go to the peer's real address and port, and
// VDP receives from a peer come back as its stand-in, from the VDP port
// the game bound. So two copies can play on one machine too
// (<ID>_NET_PORT_OFFSET moves the second one's port).
//
// Beyond one network (over a VPN such as Tailscale or ZeroTier) a
// player's LAN address means nothing to the others, so an XNADDR carries
// two: ina, the LAN address, and inaOnline, the address on the VPN (or the
// one that reaches <ID>_NET_HOSTS). Before talking to a new peer this
// machine probes both on the peer's probe port and uses the one whose
// answer names that peer. A search (the broadcast) also goes to each
// address in <ID>_NET_HOSTS, so a host elsewhere can be joined.
//
// QoS and probes: UDP on the VDP socket's real port + 20000. "XNQ?" asks
// for the data the host published with XNetQosListen ("XNQ!" + data);
// "XNP?" asks who answers ("XNP!" + the 6-byte id in its XNADDR's abEnet).
//
// Settings (Env): NET_NAME (the player's name, else the host name),
// NET_HOSTS (hosts to search directly: addresses or names, separated by
// commas or spaces), NET_IP and NET_IP2 (the LAN and beyond-the-network
// addresses to announce, else found), NET_PORT_OFFSET (added to the VDP
// port, default 0), NET_ID (a number that makes the online XUID differ).
// Testing: NET_NO_BROADCAST=1 searches the NET_HOSTS only.

namespace {

constexpr uint16_t kQosPortDelta = 20000;
constexpr uint32_t kStandInNet = 0x0AFA0000;  // 10.250.0.0/16 (host order)

uint32_t EnvU32(const char* name, uint32_t def) {
  const char* v = Env(name);
  return v && *v ? uint32_t(std::strtoul(v, nullptr, 0)) : def;
}

void NetLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void NetLog(const char* fmt, ...) {
  char buf[512];
  std::va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  WarnF("xlive: %s", buf);
}

std::string AddrText(uint32_t ina) {
  char s[INET_ADDRSTRLEN] = "?";
  in_addr ia{};
  ia.s_addr = ina;
  inet_ntop(AF_INET, &ia, s, sizeof s);
  return s;
}

uint32_t ParseAddr(const char* v) {
  in_addr ia{};
  return v && *v && inet_pton(AF_INET, v, &ia) == 1 ? uint32_t(ia.s_addr) : 0;
}

// The VDP port the game bound (it is told this one), and the real one.
std::atomic<uint16_t> g_vdp_game_port{1000};
uint16_t VdpRealPort(uint16_t game_port) { return uint16_t(game_port + EnvU32("NET_PORT_OFFSET", 0)); }
uint16_t VdpRealPort() { return VdpRealPort(g_vdp_game_port); }

// This machine's LAN address, network byte order (as in_addr.s_addr).
uint32_t LocalAddr() {
  static const uint32_t a = [] {
    if (const uint32_t v = ParseAddr(Env("NET_IP"))) return v;
    uint32_t best = 0;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
      for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        const uint32_t s = reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr;
        const bool ether = !std::strncmp(i->ifa_name, "en", 2) || !std::strncmp(i->ifa_name, "eth", 3) ||
                           !std::strncmp(i->ifa_name, "wl", 2);
        if (!best || ether) best = s;  // Wi-Fi and Ethernet over tunnels and bridges
        if (ether) break;
      }
      freeifaddrs(list);
    }
    if (!best) best = htonl(INADDR_LOOPBACK);
    NetLog("LAN address %s, VDP port %u\n", AddrText(best).c_str(), VdpRealPort());
    return best;
  }();
  return a;
}

// The hosts to search directly (NET_HOSTS), resolved once.
const std::vector<uint32_t>& DirectHosts() {
  static const std::vector<uint32_t> hosts = [] {
    std::vector<uint32_t> out;
    const char* v = Env("NET_HOSTS");
    if (!v) return out;
    std::string all = v;
    for (char& ch : all)
      if (ch == ',' || ch == ';' || ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
    for (size_t pos = 0; pos < all.size();) {
      const size_t end = std::min(all.find(' ', pos), all.size());
      const std::string name = all.substr(pos, end - pos);
      pos = end + 1;
      if (name.empty()) continue;
      addrinfo hints{}, *res = nullptr;
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_DGRAM;
      if (getaddrinfo(name.c_str(), nullptr, &hints, &res) == 0 && res) {
        const uint32_t a = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(res);
        NetLog("searching host %s (%s) directly\n", name.c_str(), AddrText(a).c_str());
        out.push_back(a);
      } else {
        NetLog("host %s: no such address\n", name.c_str());
      }
    }
    return out;
  }();
  return hosts;
}

// The address others reach this machine at from beyond its network: the
// one that reaches the first direct host, else a VPN's (100.64.0.0/10
// first), else the LAN address.
uint32_t SecondAddr() {
  static const uint32_t a = [] {
    const uint32_t lan = LocalAddr();
    if (const uint32_t v = ParseAddr(Env("NET_IP2"))) return v;
    for (uint32_t host : DirectHosts()) {
      const int fd = socket(AF_INET, SOCK_DGRAM, 0);
      if (fd < 0) break;
      sockaddr_in to{};
      to.sin_family = AF_INET;
      to.sin_port = htons(9);
      to.sin_addr.s_addr = host;
      sockaddr_in me{};
      socklen_t ml = sizeof me;
      const bool ok = connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to) == 0 &&
                      getsockname(fd, reinterpret_cast<sockaddr*>(&me), &ml) == 0 && me.sin_addr.s_addr &&
                      me.sin_addr.s_addr != htonl(INADDR_LOOPBACK);
      close(fd);
      if (ok) return uint32_t(me.sin_addr.s_addr);
    }
    uint32_t best = 0;
    bool best_cgnat = false;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
      for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        const uint32_t s = reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr;
        if (s == lan) continue;
        const bool cgnat = (ntohl(s) & 0xFFC00000u) == 0x64400000u;  // 100.64.0.0/10
        bool vpn = cgnat;
        for (const char* pre : {"utun", "zt", "feth", "ipsec", "ppp", "tun", "tap", "wg", "tailscale"})
          vpn = vpn || !std::strncmp(i->ifa_name, pre, std::strlen(pre));
        if (vpn && (!best || (cgnat && !best_cgnat))) {
          best = s;
          best_cgnat = cgnat;
        }
      }
      freeifaddrs(list);
    }
    return best ? best : lan;
  }();
  return a;
}

std::string PlayerName() {
  static const std::string n = [] {
    std::string s;
    if (const char* v = Env("NET_NAME"); v && *v) {
      s = v;
    } else {
      char h[256] = {};
      gethostname(h, sizeof h - 1);
      s = h;
      if (auto dot = s.find('.'); dot != std::string::npos) s.resize(dot);
      for (char& ch : s)
        if (ch == '-' || ch == '_') ch = ' ';
    }
    s = s.substr(0, 15);  // XUSER_NAME_SIZE - 1
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s.empty() ? std::string(kUserName) : s;
  }();
  return n;
}

// The online XUID: differs per machine (and per NET_ID), so players in a
// session never share one. The offline XUID stays kXuid: save folders use it.
uint64_t OnlineXuid() {
  static const uint64_t x = [] {
    uint64_t h = 1469598103934665603ull;  // FNV-1a of the name and id
    for (char ch : PlayerName()) h = (h ^ uint8_t(ch)) * 1099511628211ull;
    h = (h ^ EnvU32("NET_ID", 0)) * 1099511628211ull;
    h ^= uint64_t(LocalAddr()) << 16 ^ VdpRealPort();
    return 0x0009000000000000ull | (h & 0x0000FFFFFFFFFFFFull);
  }();
  return x;
}

// This machine's 6-byte id in its XNADDR (abEnet), from the online XUID.
void OwnEnet(uint8_t* e) {
  const uint64_t x = OnlineXuid();
  for (int i = 0; i < 6; i++) e[i] = uint8_t(x >> (8 * i));
  e[0] = (e[0] & 0xFE) | 0x02;  // a locally administered unicast MAC
}

// XNADDR { IN_ADDR ina; IN_ADDR inaOnline; WORD wPortOnline; BYTE abEnet[6];
//          BYTE abOnline[20]; } (36 bytes). wPortOnline is network order.
void WriteOwnXnAddr(gaddr p) {
  uint8_t* b = static_cast<uint8_t*>(GPtr(p));
  std::memset(b, 0, 36);
  const uint32_t ina = LocalAddr(), second = SecondAddr();
  std::memcpy(b + 0, &ina, 4);
  std::memcpy(b + 4, &second, 4);
  const uint16_t port = htons(VdpRealPort());
  std::memcpy(b + 8, &port, 2);
  OwnEnet(b + 10);
  const uint64_t x = OnlineXuid();
  for (int i = 0; i < 8; i++) b[16 + i] = uint8_t(x >> (8 * i));
  static std::once_flag logged;
  std::call_once(logged, [&] {
    if (second != ina) NetLog("also reachable at %s (beyond this network)\n", AddrText(second).c_str());
  });
}

uint16_t XnAddrPort(gaddr xna) {
  uint16_t port;
  std::memcpy(&port, static_cast<uint8_t*>(GPtr(xna)) + 8, 2);
  return port ? port : htons(VdpRealPort());
}

// Peers: stand-in address <-> (real address, real port), network order.
struct Peer {
  uint32_t ina;
  uint16_t port;
};
std::mutex g_net_mu;
std::vector<Peer> g_peers;  // g_peers[i] is the stand-in kStandInNet + i + 1
std::set<uint32_t> g_vdp;   // the guest's VDP sockets
std::vector<uint8_t> g_qos_data;  // published with XNetQosListen

uint32_t StandInFor(uint32_t ina, uint16_t port) {
  std::lock_guard lk(g_net_mu);
  size_t i = 0;
  for (; i < g_peers.size(); i++)
    if (g_peers[i].ina == ina && g_peers[i].port == port) break;
  if (i == g_peers.size()) {
    g_peers.push_back({ina, port});
    NetLog("peer %zu is %s:%u\n", i + 1, AddrText(ina).c_str(), ntohs(port));
  }
  return htonl(kStandInNet + uint32_t(i + 1));
}

bool RealFor(uint32_t stand_in, Peer* out) {
  const uint32_t h = ntohl(stand_in);
  if ((h & 0xFFFF0000u) != kStandInNet) return false;
  std::lock_guard lk(g_net_mu);
  const uint32_t i = (h & 0xFFFF) - 1;
  if (i >= g_peers.size()) return false;
  *out = g_peers[i];
  return true;
}

bool IsVdp(uint32_t s) {
  std::lock_guard lk(g_net_mu);
  return g_vdp.count(s) != 0;
}

// A guest sockaddr_in: { WORD family; WORD port (network order); IN_ADDR }.
struct GuestSin {
  gaddr p;
  uint16_t port;
  uint32_t ina;
  explicit GuestSin(gaddr a) : p(a) {
    std::memcpy(&port, static_cast<uint8_t*>(GPtr(p)) + 2, 2);
    std::memcpy(&ina, static_cast<uint8_t*>(GPtr(p)) + 4, 4);
  }
  void Set(uint32_t new_ina, uint16_t new_port) const {
    std::memcpy(static_cast<uint8_t*>(GPtr(p)) + 2, &new_port, 2);
    std::memcpy(static_cast<uint8_t*>(GPtr(p)) + 4, &new_ina, 4);
  }
  void Restore() const { Set(ina, port); }
};

void RandomBytes(uint8_t* b, size_t n) {
  static std::random_device rd;
  for (size_t i = 0; i < n; i++) b[i] = uint8_t(rd());
}

// Answers QoS requests and probes, from the first XNADDR on.
void QosServe() {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(uint16_t(VdpRealPort() + kQosPortDelta));
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    NetLog("QoS: cannot listen on UDP %u\n", ntohs(a.sin_port));
    close(fd);
    return;
  }
  NetLog("QoS: answering on UDP %u\n", ntohs(a.sin_port));
  uint8_t buf[64];
  for (;;) {
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    const ssize_t n = recvfrom(fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n >= 4 && !std::memcmp(buf, "XNP?", 4)) {
      uint8_t out[10] = {'X', 'N', 'P', '!'};
      OwnEnet(out + 4);
      sendto(fd, out, sizeof out, 0, reinterpret_cast<sockaddr*>(&from), fl);
    } else if (n >= 4 && !std::memcmp(buf, "XNQ?", 4)) {
      std::vector<uint8_t> out = {'X', 'N', 'Q', '!'};
      {
        std::lock_guard lk(g_net_mu);
        out.insert(out.end(), g_qos_data.begin(), g_qos_data.end());
      }
      sendto(fd, out.data(), out.size(), 0, reinterpret_cast<sockaddr*>(&from), fl);
    }
  }
}

void StartResponder() {
  static std::once_flag started;
  std::call_once(started, [] { std::thread(QosServe).detach(); });
}

// Asks one host for its QoS data; true and the data if it answered.
bool QosAsk(uint32_t ina, uint16_t vdp_port_net, std::vector<uint8_t>* data, uint32_t* rtt_ms) {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return false;
  timeval tv{0, 250000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(uint16_t(ntohs(vdp_port_net) + kQosPortDelta));
  to.sin_addr.s_addr = ina;
  bool ok = false;
  for (int attempt = 0; attempt < 3 && !ok; attempt++) {
    const auto t0 = std::chrono::steady_clock::now();
    sendto(fd, "XNQ?", 4, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    uint8_t buf[2048];
    const ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n >= 4 && !std::memcmp(buf, "XNQ!", 4)) {
      data->assign(buf + 4, buf + n);
      *rtt_ms = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count());
      ok = true;
    }
  }
  close(fd);
  return ok;
}

// Which of a peer's two addresses answers as that peer (0: neither). The
// LAN address wins when both do.
uint32_t ProbeAddresses(const uint32_t* cand, uint16_t vdp_port_net, const uint8_t* enet) {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return 0;
  timeval tv{0, 100000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  uint32_t found = 0;
  for (int round = 0; round < 3 && !found; round++) {
    for (int i = 0; i < 2; i++) {
      sockaddr_in to{};
      to.sin_family = AF_INET;
      to.sin_port = htons(uint16_t(ntohs(vdp_port_net) + kQosPortDelta));
      to.sin_addr.s_addr = cand[i];
      sendto(fd, "XNP?", 4, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (std::chrono::steady_clock::now() < deadline) {
      uint8_t buf[64];
      sockaddr_in from{};
      socklen_t fl = sizeof from;
      const ssize_t got = recvfrom(fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
      if (got < 0) {
        if (found) break;  // the second chance for the LAN address is over
        continue;
      }
      if (got != 10 || std::memcmp(buf, "XNP!", 4) || std::memcmp(buf + 4, enet, 6)) continue;
      if (from.sin_addr.s_addr == cand[0]) {
        found = cand[0];
        break;
      }
      if (!found) {
        found = from.sin_addr.s_addr;
        tv = {0, 60000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
      }
    }
  }
  close(fd);
  return found;
}

// The address to use for the peer with this XNADDR (network order).
std::mutex g_route_mu;
struct Route {
  uint32_t ina;
  std::chrono::steady_clock::time_point until;
};
std::map<uint64_t, Route> g_routes;  // by the peer's abEnet

uint32_t ReachableAddr(gaddr xna) {
  const uint8_t* b = static_cast<const uint8_t*>(GPtr(xna));
  uint32_t cand[2];
  std::memcpy(&cand[0], b + 0, 4);
  std::memcpy(&cand[1], b + 4, 4);
  uint8_t own[6];
  OwnEnet(own);
  if (!cand[1] || cand[1] == cand[0] || !std::memcmp(own, b + 10, 6)) return cand[0];
  uint64_t key = 0;
  std::memcpy(&key, b + 10, 6);
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lk(g_route_mu);
    if (auto it = g_routes.find(key); it != g_routes.end() && it->second.until > now) return it->second.ina;
  }
  StartResponder();
  const uint32_t found = ProbeAddresses(cand, XnAddrPort(xna), b + 10);
  const uint32_t use = found ? found : cand[0];
  NetLog("peer at %s or %s: %s %s\n", AddrText(cand[0]).c_str(), AddrText(cand[1]).c_str(),
         found ? "using" : "no answer, trying", AddrText(use).c_str());
  std::lock_guard lk(g_route_mu);
  g_routes[key] = {use, now + (found ? std::chrono::hours(24) : std::chrono::seconds(60))};
  return use;
}

}  // namespace

HLE_NAMED("xlive.dll", "#1", XWSAStartup, 2) { return Ws2(c, "WSAStartup", 2); }
HLE_NAMED("xlive.dll", "#2", XWSACleanup, 0) { return Ws2(c, "WSACleanup", 0); }
HLE_NAMED("xlive.dll", "#3", XCreateSocket, 3) {
  const uint32_t af = uint32_t(Arg(c, 0)), type = uint32_t(Arg(c, 1));
  uint32_t proto = uint32_t(Arg(c, 2));
  const bool vdp = proto == 254;
  if (vdp) proto = type == 2 ? 17 : 0;  // VDP -> UDP (SOCK_DGRAM)
  const uint64_t s = CallGuest(c, ThunkFor("ws2_32.dll", "socket"), {af, type, proto});
  if (vdp && uint32_t(s) != 0xFFFFFFFFu) {
    std::lock_guard lk(g_net_mu);
    g_vdp.insert(uint32_t(s));
  }
  return s;
}
HLE_NAMED("xlive.dll", "#4", XSocketClose, 1) {
  {
    std::lock_guard lk(g_net_mu);
    g_vdp.erase(uint32_t(Arg(c, 0)));
  }
  return Ws2(c, "closesocket", 1);
}
HLE_NAMED("xlive.dll", "#5", XSocketShutdown, 2) { return Ws2(c, "shutdown", 2); }
HLE_NAMED("xlive.dll", "#6", XSocketIOCTLSocket, 3) { return Ws2(c, "ioctlsocket", 3); }
HLE_NAMED("xlive.dll", "#7", XSocketSetSockOpt, 5) { return Ws2(c, "setsockopt", 5); }
HLE_NAMED("xlive.dll", "#9", XSocketGetSockName, 3) {
  const uint64_t r = Ws2(c, "getsockname", 3);
  const gaddr sa = Arg(c, 1);
  if (uint32_t(r) == 0 && sa && IsVdp(uint32_t(Arg(c, 0)))) {
    const GuestSin g(sa);  // the game sees the VDP port it bound, moved or not
    if (g.port == htons(VdpRealPort())) g.Set(g.ina, htons(g_vdp_game_port));
  }
  return r;
}
HLE_NAMED("xlive.dll", "#11", XSocketBind, 3) {
  const gaddr sa = Arg(c, 1);
  if (!sa || !IsVdp(uint32_t(Arg(c, 0)))) return Ws2(c, "bind", 3);
  const GuestSin g(sa);
  if (!g.port) return Ws2(c, "bind", 3);
  g_vdp_game_port = ntohs(g.port);
  g.Set(g.ina, htons(VdpRealPort()));
  const uint64_t r = Ws2(c, "bind", 3);
  g.Restore();
  return r;
}
HLE_NAMED("xlive.dll", "#12", XSocketConnect, 3) { return Ws2(c, "connect", 3); }
HLE_NAMED("xlive.dll", "#13", XSocketListen, 2) { return Ws2(c, "listen", 2); }
HLE_NAMED("xlive.dll", "#14", XSocketAccept, 3) { return Ws2(c, "accept", 3); }
HLE_NAMED("xlive.dll", "#15", XSocketSelect, 5) { return Ws2(c, "select", 5); }
HLE_NAMED("xlive.dll", "#18", XSocketRecv, 4) { return Ws2(c, "recv", 4); }
HLE_NAMED("xlive.dll", "#20", XSocketRecvFrom, 6) {
  const uint64_t r = Ws2(c, "recvfrom", 6);
  const gaddr from = Arg(c, 4);
  if (uint32_t(r) != 0xFFFFFFFFu && from && IsVdp(uint32_t(Arg(c, 0)))) {
    const GuestSin g(from);  // a peer: its stand-in, from the game's VDP port
    g.Set(StandInFor(g.ina, g.port), htons(g_vdp_game_port));
  }
  return r;
}
HLE_NAMED("xlive.dll", "#22", XSocketSend, 4) { return Ws2(c, "send", 4); }
HLE_NAMED("xlive.dll", "#24", XSocketSendTo, 6) {
  const gaddr to = Arg(c, 4);
  if (!to) return Ws2(c, "sendto", 6);
  const GuestSin g(to);
  if (!IsVdp(uint32_t(Arg(c, 0)))) {
    // A search for LAN sessions (a broadcast) also goes to the direct hosts.
    const bool search = g.ina == htonl(INADDR_BROADCAST) && !DirectHosts().empty();
    static const bool no_broadcast = EnvU32("NET_NO_BROADCAST", 0) != 0;
    const uint64_t r = search && no_broadcast ? uint64_t(Arg(c, 2)) : Ws2(c, "sendto", 6);
    if (search) {
      for (uint32_t host : DirectHosts()) {
        g.Set(host, g.port);
        Ws2(c, "sendto", 6);
      }
      g.Restore();
    }
    return r;
  }
  Peer peer{};
  if (!RealFor(g.ina, &peer)) return Ws2(c, "sendto", 6);
  g.Set(peer.ina, peer.port);
  const uint64_t r = Ws2(c, "sendto", 6);
  g.Restore();
  return r;
}
HLE_NAMED("xlive.dll", "#26", XSocketInet_Addr, 1) { return Ws2(c, "inet_addr", 1); }
HLE_NAMED("xlive.dll", "#27", XSocketWSAGetLastError, 0) { return Ws2(c, "WSAGetLastError", 0); }
HLE_NAMED("xlive.dll", "#38", XSocketNTOHS, 1) { return __builtin_bswap16(uint16_t(Arg(c, 0))); }
HLE_NAMED("xlive.dll", "#39", XSocketNTOHL, 1) { return __builtin_bswap32(uint32_t(Arg(c, 0))); }

// ---- XNet ------------------------------------------------------------------

HLE_NAMED("xlive.dll", "#51", XNetStartup, 1) { return 0; }
HLE_NAMED("xlive.dll", "#52", XNetCleanup, 0) { return 0; }
HLE_NAMED("xlive.dll", "#57", XNetXnAddrToInAddr, 3) {
  const gaddr xna = Arg(c, 0), out = Arg(c, 2);
  if (!xna || !out) return kErrorInvalidParameter;
  Wr32(out, StandInFor(ReachableAddr(xna), XnAddrPort(xna)));
  return 0;
}
HLE_NAMED("xlive.dll", "#58", XNetServerToInAddr, 3) {
  if (gaddr p = Arg(c, 2)) Wr32(p, uint32_t(Arg(c, 0)));
  return 0;
}
HLE_NAMED("xlive.dll", "#63", XNetUnregisterInAddr, 1) { return 0; }
HLE_NAMED("xlive.dll", "#66", XNetGetConnectStatus, 1) { return 0; }  // XNET_CONNECT_STATUS_IDLE
// XNetQosListen(pxnkid, pb, cb, dwBitsPerSec, dwFlags).
HLE_NAMED("xlive.dll", "#69", XNetQosListen, 5) {
  const gaddr pb = Arg(c, 1);
  const uint32_t cb = uint32_t(Arg(c, 2)), flags = uint32_t(Arg(c, 4));
  if ((flags & 4) && pb && cb) {  // XNET_QOS_LISTEN_SET_DATA
    std::lock_guard lk(g_net_mu);
    const uint8_t* b = static_cast<const uint8_t*>(GPtr(pb));
    g_qos_data.assign(b, b + cb);
  }
  if (flags & 1) StartResponder();  // XNET_QOS_LISTEN_ENABLE
  return 0;
}
// XNetQosLookup(cxna, apxna, apxnkid, apxnkey, cina, aina, adwServiceId,
//   cProbes, dwBitsPerSec, dwFlags, hEvent, ppxnqos). Answered at once:
// XNQOS { UINT cxnqos; UINT cxnqosPending; XNQOSINFO axnqosinfo[]; },
// XNQOSINFO { BYTE bFlags, bReserved; WORD cProbesXmit, cProbesRecv, cbData;
//   BYTE* pbData; WORD wRttMinInMsecs, wRttMedInMsecs;
//   DWORD dwUpBitsPerSec, dwDnBitsPerSec; } (24 bytes). The block and the
// data stay allocated (XNetQosRelease frees nothing): a few bytes a search.
HLE_NAMED("xlive.dll", "#70", XNetQosLookup, 12) {
  const uint32_t n = uint32_t(Arg(c, 0));
  const gaddr apxna = Arg(c, 1), ev = Arg(c, 10), pp = Arg(c, 11);
  if (!pp) return kErrorInvalidParameter;
  const gaddr q = HeapAllocProcess(8 + 24 * std::max<uint32_t>(n, 1), true);
  Wr32(q + 0, n);
  Wr32(q + 4, 0);
  for (uint32_t i = 0; i < n; i++) {
    const gaddr info = q + 8 + 24 * i;
    const gaddr xna = apxna ? Rd32(apxna + 4 * i) : 0;
    std::vector<uint8_t> data;
    uint32_t rtt = 0;
    uint8_t flags = 0x01;  // XNET_XNQOSINFO_COMPLETE
    if (xna) {
      const uint32_t ina = ReachableAddr(xna);
      const uint16_t port = XnAddrPort(xna);
      if (QosAsk(ina, port, &data, &rtt))  // TARGET_CONTACTED, DATA_RECEIVED
        flags |= 0x02 | (data.empty() ? 0 : 0x08);
      NetLog("QoS: %s:%u %s, %zu bytes, %u ms\n", AddrText(ina).c_str(), ntohs(port),
             (flags & 2) ? "answered" : "did not answer", data.size(), rtt);
    }
    Wr8(info + 0, flags);
    Wr16(info + 2, 3);
    Wr16(info + 4, (flags & 2) ? 3 : 0);
    Wr16(info + 6, uint16_t(data.size()));
    if (!data.empty()) {
      const gaddr pb = HeapAllocProcess(uint32_t(data.size()), false);
      std::memcpy(GPtr(pb), data.data(), data.size());
      Wr32(info + 8, pb);
    }
    Wr16(info + 12, uint16_t(rtt ? rtt : 1));
    Wr16(info + 14, uint16_t(rtt ? rtt : 1));
    Wr32(info + 16, 100000000);
    Wr32(info + 20, 100000000);
  }
  Wr32(pp, q);
  if (ev) SignalEventHandle(uint32_t(ev), false);
  return 0;
}
HLE_NAMED("xlive.dll", "#72", XNetQosRelease, 1) { return 0; }
HLE_NAMED("xlive.dll", "#73", XNetGetTitleXnAddr, 1) {
  if (gaddr p = Arg(c, 0)) WriteOwnXnAddr(p);
  StartResponder();  // peers probe which of this machine's addresses reaches it
  return 2 | 4;      // XNET_GET_XNADDR_ETHERNET | XNET_GET_XNADDR_STATIC
}
HLE_NAMED("xlive.dll", "#75", XNetGetEthernetLinkStatus, 0) {
  return 0x1 | 0x2 | 0x8;  // active, 100 Mbps, full duplex
}
HLE_NAMED("xlive.dll", "#84", XNetSetSystemLinkPort, 1) { return 0; }

// ---- notifications and overlapped results -----------------------------------

HLE_NAMED("xlive.dll", "#5270", XNotifyCreateListener, 2) {  // (ULONGLONG qwAreas)
  const uint32_t areas = uint32_t(Arg(c, 0));
  const uint32_t h = NewEventHandle(true, true);
  std::lock_guard<std::mutex> l(g_mu);
  Listener& li = g_listeners[h];
  li.areas = areas;
  // xliveless's start-up sequence: the guide opens and closes (the sign-in
  // UI), then every state the game may wait for is announced once.
  const std::pair<uint32_t, uint32_t> sequence[] = {
      {kXnSysUi, 1},
      {kXnSysUi, 0},
      {kXnSysSigninChanged, 1},  // bit mask of signed-in users
      {kXnSysStorageDevicesChanged, 0},
      {kXnSysProfileSettingChanged, 1},
      {kXnSysInputDevicesChanged, 0},
      {kXnSysInputDeviceConfigChanged, 1},
      {kXnLiveConnectionChanged, 0},
      {kXnLiveContentInstalled, 0},
      {kXnLiveMembershipPurchased, 0},
  };
  for (const auto& n : sequence)
    if (Matches(areas, n.first)) li.queue.push_back(n);
  if (li.queue.empty()) ResetEventHandle(h);
  return h;
}

HLE_NAMED("xlive.dll", "#651", XNotifyGetNext, 4) {
  const uint32_t h = uint32_t(Arg(c, 0)), filter = uint32_t(Arg(c, 1));
  const gaddr pid = Arg(c, 2), pparam = Arg(c, 3);
  std::lock_guard<std::mutex> l(g_mu);
  auto it = g_listeners.find(h);
  if (it == g_listeners.end()) return 0;
  auto& q = it->second.queue;
  auto n = q.begin();
  while (n != q.end() && filter && n->first != filter) ++n;
  if (n == q.end()) return 0;
  if (pid) Wr32(pid, n->first);
  if (pparam) Wr32(pparam, n->second);
  q.erase(n);
  if (q.empty()) ResetEventHandle(h);
  return 1;
}

HLE_NAMED("xlive.dll", "#652", XNotifyPositionUI, 1) { return 0; }

HLE_NAMED("xlive.dll", "#1082", XGetOverlappedExtendedError, 1) {
  gaddr ov = Arg(c, 0);
  return ov ? Rd32(ov + 24) : kErrorInvalidParameter;
}
HLE_NAMED("xlive.dll", "#1083", XGetOverlappedResult, 3) {
  gaddr ov = Arg(c, 0);
  if (gaddr r = Arg(c, 1)) Wr32(r, Rd32(ov + 4));
  return Rd32(ov + 0);
}
HLE_NAMED("xlive.dll", "#5254", XCancelOverlapped, 1) { return 0; }

HLE_NAMED("xlive.dll", "#5251", XCloseHandle, 1) {
  const uint32_t h = uint32_t(Arg(c, 0));
  if (!h) return 0;
  {
    std::lock_guard<std::mutex> l(g_mu);
    g_listeners.erase(h);
    g_ach_enums.erase(h);
  }
  return CloseHandleValue(h) ? 1 : 0;
}

// Every enumeration is empty, except an achievement enumerator while a port
// has achievements on: that one returns the unlocked rows, strings packed
// after them in the caller's buffer. A buffer smaller than the size reported
// at create time is left empty rather than written past.
HLE_NAMED("xlive.dll", "#5256", XEnumerate, 5) {
  const uint32_t hnd = uint32_t(Arg(c, 0));
  const gaddr buf = Arg(c, 1);
  const uint32_t cb = uint32_t(Arg(c, 2));
  const gaddr pcount = Arg(c, 3), ov = Arg(c, 4);
  AchEnum en;
  bool fresh = false;
  {
    std::lock_guard<std::mutex> l(g_mu);
    auto it = g_ach_enums.find(hnd);
    if (it != g_ach_enums.end()) {
      en = it->second;
      fresh = !it->second.used;
      it->second.used = true;
    }
  }
  auto none = [&] {
    if (ov) return Complete(ov, kErrorNoMoreFiles, 0);
    if (!pcount) return kErrorInvalidParameter;
    Wr32(pcount, 0);
    return kErrorNoMoreFiles;
  };
  const AchievementHandler h = AchHandler();
  if (!fresh || !AchEnums(h)) return none();
  const auto items = h.current_unlocked(en.start, en.count);
  if (items.empty()) return none();
  const uint32_t bytes = h.enum_buffer_bytes(uint32_t(items.size()));
  if (!buf || cb < bytes) {
    WarnF("xlive: achievement enumerate buffer is %u bytes, %u needed; returning none\n", cb, bytes);
    return none();
  }
  std::memset(GPtr(buf), 0, bytes);
  const uint32_t label_chars = h.enum_label_chars();
  const uint32_t desc_chars = h.enum_description_chars();
  gaddr str = buf + 36 * items.size();
  for (size_t i = 0; i < items.size(); i++) {
    const gaddr row = buf + 36 * i;
    Wr32(row + 0, items[i].id);
    Wr32(row + 4, str);
    str += WriteWide(str, items[i].label, label_chars);
    Wr32(row + 8, str);
    str += WriteWide(str, items[i].description, desc_chars);
    Wr32(row + 12, str);
    str += WriteWide(str, items[i].description, desc_chars);
    Wr32(row + 16, 0);  // image
    Wr32(row + 20, uint32_t(std::max(0, items[i].points)));
    uint32_t lo = 0, hi = 0;
    UnixToFileTime(items[i].unlocked_at, &lo, &hi);
    Wr32(row + 24, lo);
    Wr32(row + 28, hi);
    Wr32(row + 32, 1);  // XACHIEVEMENT_TYPE_COMPLETION; a set FILETIME means unlocked
  }
  if (ov) return Complete(ov, kErrorSuccess, uint32_t(items.size()));
  if (pcount) Wr32(pcount, uint32_t(items.size()));
  return kErrorSuccess;
}

// ---- XLive lifetime and rendering hooks --------------------------------------

HLE_NAMED("xlive.dll", "#5297", XLiveInitializeEx, 2) { return 0; }
HLE_NAMED("xlive.dll", "#5003", XLiveUninitialize, 0) { return 0; }
HLE_NAMED("xlive.dll", "#5002", XLiveRender, 0) { return 0; }
HLE_NAMED("xlive.dll", "#5005", XLiveOnCreateDevice, 2) { return 0; }
HLE_NAMED("xlive.dll", "#5007", XLiveOnResetDevice, 1) { return 0; }
HLE_NAMED("xlive.dll", "#5030", XLivePreTranslateMessage, 1) { return 0; }  // not the guide's
HLE_NAMED("xlive.dll", "#5022", XLiveGetUpdateInformation, 1) { return 0xFFFFFFFF; }  // no update
HLE_NAMED("xlive.dll", "#5024", XLiveUpdateSystem, 1) { return 0; }
HLE_NAMED("xlive.dll", "#5310", XOnlineStartup, 0) { return 0; }
HLE_NAMED("xlive.dll", "#5311", XOnlineCleanup, 0) { return 0; }
HLE_NAMED("xlive.dll", "#5324", XOnlineGetNatType, 0) { return 1; }  // NAT_OPEN

HLE_NAMED("xlive.dll", "#5008", XHVCreateEngine, 3) {
  if (gaddr p = Arg(c, 1)) Wr32(p, DummyHandle());
  if (gaddr p = Arg(c, 2)) Wr32(p, VoiceEngine());
  return 0;
}

// ---- IXHV2Engine (voice chat): no voice. stdcall methods with `this` first;
// the argument counts are the xhv2.h signatures (a XUID takes two slots).
HLE_NAMED("xlive.dll", "IXHV2Engine::#0", XhvAddRef, 1) { return 1; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#1", XhvRelease, 1) { return 1; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#2", XhvLock, 2) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#3", XhvStartLocalProcessingModes, 4) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#4", XhvStopLocalProcessingModes, 4) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#5", XhvStartRemoteProcessingModes, 5) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#6", XhvStopRemoteProcessingModes, 5) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#7", XhvSetMaxDecodePackets, 2) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#8", XhvRegisterLocalTalker, 2) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#9", XhvUnregisterLocalTalker, 2) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#10", XhvRegisterRemoteTalker, 6) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#11", XhvUnregisterRemoteTalker, 3) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#12", XhvGetRemoteTalkers, 3) {
  if (gaddr p = Arg(c, 1)) Wr32(p, 0);
  return 0;
}
HLE_NAMED("xlive.dll", "IXHV2Engine::#13", XhvIsHeadsetPresent, 2) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#14", XhvIsLocalTalking, 2) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#15", XhvIsRemoteTalking, 3) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#16", XhvGetDataReadyFlags, 1) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#17", XhvGetLocalChatData, 5) {
  if (gaddr p = Arg(c, 3)) Wr32(p, 0);
  if (gaddr p = Arg(c, 4)) Wr32(p, 0);
  return 0x8000000A;  // E_PENDING: no data
}
HLE_NAMED("xlive.dll", "IXHV2Engine::#18", XhvSetPlaybackPriority, 5) { return 0; }
HLE_NAMED("xlive.dll", "IXHV2Engine::#19", XhvSubmitIncomingChatData, 5) { return 0; }

// ---- guide UI: never shown -------------------------------------------------

// The UI is not drawn, but a title that asked for it waits for the system's
// notices that it opened and closed (it stops reading its input meanwhile):
// every listener is told both, at once.
void AnnounceUiClosed() {
  std::vector<uint32_t> handles;
  {
    std::lock_guard<std::mutex> l(g_mu);
    for (auto& [h, li] : g_listeners) {
      if (!Matches(li.areas, kXnSysUi)) continue;
      li.queue.push_back({kXnSysUi, 1});
      li.queue.push_back({kXnSysUi, 0});
      handles.push_back(h);
    }
  }
  for (uint32_t h : handles) SignalEventHandle(h, false);
}

HLE_NAMED("xlive.dll", "#5214", XShowPlayerReviewUI, 3) { AnnounceUiClosed(); return 0; }
HLE_NAMED("xlive.dll", "#5215", XShowGuideUI, 1) { AnnounceUiClosed(); return 0; }
HLE_NAMED("xlive.dll", "#5252", XShowGamerCardUI, 3) { AnnounceUiClosed(); return 0; }
HLE_NAMED("xlive.dll", "#5260", XShowSigninUI, 2) { AnnounceUiClosed(); return 0; }
HLE_NAMED("xlive.dll", "#5365", XShowMarketplaceUI, 5) {  // (.., ULONGLONG offer, ..)
  AnnounceUiClosed();
  return 0;
}

// ---- protected data and PBuffers ---------------------------------------------

namespace {
// XLiveProtectData / XLiveUnprotectData: a plain copy.
uint32_t CopyData(Ctx& c) {
  const gaddr in = Arg(c, 0), out = Arg(c, 2), psize = Arg(c, 3);
  const uint32_t n = uint32_t(Arg(c, 1));
  if (!psize) return HresultFromWin32(kErrorInvalidParameter);
  if (Rd32(psize) < n || !out) {
    Wr32(psize, n);
    return HresultFromWin32(kErrorInsufficientBuffer);
  }
  std::memmove(GPtr(out), GPtr(in), n);
  Wr32(psize, n);
  return 0;
}
}  // namespace
HLE_NAMED("xlive.dll", "#5034", XLiveProtectData, 5) { return CopyData(c); }
HLE_NAMED("xlive.dll", "#5035", XLiveUnprotectData, 5) { return CopyData(c); }
HLE_NAMED("xlive.dll", "#5036", XLiveCreateProtectedDataContext, 2) {
  gaddr ph = Arg(c, 1);
  if (!ph) return 1;
  Wr32(ph, DummyHandle());
  return 0;
}
HLE_NAMED("xlive.dll", "#5037", XLiveQueryProtectedDataInformation, 2) { return 0; }
HLE_NAMED("xlive.dll", "#5038", XLiveCloseProtectedDataContext, 1) {
  CloseHandleValue(uint32_t(Arg(c, 0)));
  return 0;
}

HLE_NAMED("xlive.dll", "#5016", XLivePBufferAllocate, 2) {
  const uint32_t size = uint32_t(Arg(c, 0));
  const gaddr pp = Arg(c, 1);
  if (!pp) return 0x8007000E;  // E_OUTOFMEMORY
  gaddr b = HeapAllocProcess(8 + uint64_t(size), true);
  if (!b) return 0x8007000E;
  Wr32(b, kPBufferMagic);
  Wr32(b + 4, size);
  Wr32(pp, b);
  return 0;
}
HLE_NAMED("xlive.dll", "#5017", XLivePBufferFree, 1) {
  gaddr b = Arg(c, 0);
  if (b && Rd32(b) == kPBufferMagic) {
    Wr32(b, 0);
    HeapFreeProcess(b);
  }
  return 0;
}
HLE_NAMED("xlive.dll", "#5018", XLivePBufferGetByte, 3) {
  const gaddr b = Arg(c, 0), out = Arg(c, 2);
  const uint32_t off = uint32_t(Arg(c, 1));
  if (!out || !PBufferRange(b, off, 1)) return 0xFFFFFFFF;
  Wr8(out, Rd8(b + 8 + off));
  return 0;
}
HLE_NAMED("xlive.dll", "#5019", XLivePBufferSetByte, 3) {
  const gaddr b = Arg(c, 0);
  const uint32_t off = uint32_t(Arg(c, 1));
  if (!PBufferRange(b, off, 1)) return 0xFFFFFFFF;
  Wr8(b + 8 + off, uint8_t(Arg(c, 2)));
  return 0;
}
HLE_NAMED("xlive.dll", "#5020", XLivePBufferGetDWORD, 3) {
  const gaddr b = Arg(c, 0), out = Arg(c, 2);
  const uint32_t off = uint32_t(Arg(c, 1));
  if (!out || !PBufferRange(b, off, 4)) return 0xFFFFFFFF;
  Wr32(out, Rd32(b + 8 + off));
  return 0;
}
HLE_NAMED("xlive.dll", "#5021", XLivePBufferSetDWORD, 3) {
  const gaddr b = Arg(c, 0);
  const uint32_t off = uint32_t(Arg(c, 1));
  if (!PBufferRange(b, off, 4)) return 0xFFFFFFFF;
  Wr32(b + 8 + off, uint32_t(Arg(c, 2)));
  return 0;
}
HLE_NAMED("xlive.dll", "#5294", XLivePBufferGetByteArray, 4) {
  const gaddr b = Arg(c, 0), out = Arg(c, 2);
  const uint32_t off = uint32_t(Arg(c, 1)), n = uint32_t(Arg(c, 3));
  if (!out || !PBufferRange(b, off, n)) return 0xFFFFFFFF;
  std::memmove(GPtr(out), GPtr(b + 8 + off), n);
  return 0;
}
HLE_NAMED("xlive.dll", "#5295", XLivePBufferSetByteArray, 4) {
  const gaddr b = Arg(c, 0), in = Arg(c, 2);
  const uint32_t off = uint32_t(Arg(c, 1)), n = uint32_t(Arg(c, 3));
  if (!in || !PBufferRange(b, off, n)) return 0xFFFFFFFF;
  std::memmove(GPtr(b + 8 + off), GPtr(in), n);
  return 0;
}

// ---- users ----------------------------------------------------------------

// The sign-in state user 0 reports: 1, eXUserSigninState_SignedInLocally
// (default), or 2, SignedInToLive with <ID>_XLIVE_SIGNIN=live. Titles whose
// multiplayer menus are offered only to a user signed in to the service need
// the second; nothing here connects to it.
uint32_t SigninState() {
  static const char* mode = Env("XLIVE_SIGNIN");
  static const uint32_t state = mode && std::strcmp(mode, "live") == 0 ? 2 : 1;
  static const bool logged = (WarnF("xlive: sign-in state reported to the title: %u\n", state), true);
  (void)logged;
  return state;
}

HLE_NAMED("xlive.dll", "#5262", XUserGetSigninState, 1) {
  return Arg(c, 0) == 0 ? SigninState() : 0;
}

HLE_NAMED("xlive.dll", "#5263", XUserGetName, 3) {
  const gaddr buf = Arg(c, 1);
  const uint32_t cap = uint32_t(Arg(c, 2));
  if (Arg(c, 0) != 0 || !buf) return kErrorNoSuchUser;
  CopyOut(buf, cap, PlayerName());
  return kErrorSuccess;
}

// XUSER_SIGNIN_INFO: { XUID xuid; dwInfoFlags; UserSigninState;
//   dwGuestNumber; dwSponsorUserIndex; char szUserName[16]; }
HLE_NAMED("xlive.dll", "#5267", XUserGetSigninInfo, 3) {
  const gaddr info = Arg(c, 2);
  if (!info) return kErrorInvalidParameter;
  std::memset(GPtr(info), 0, 40);
  if (Arg(c, 0) != 0) return kErrorNoSuchUser;  // xuid stays INVALID_XUID (0)
  // The online XUID (for players in a session) is this machine's; the
  // offline one is xliveless's, which save folders are named after.
  Wr64(info + 0, (Arg(c, 1) & 1) ? OnlineXuid() : kXuid);
  Wr32(info + 8, 1);   // XUSER_INFO_FLAG_LIVE_ENABLED
  Wr32(info + 12, SigninState());
  PutStr(info + 24, PlayerName());
  return kErrorSuccess;
}

HLE_NAMED("xlive.dll", "#5265", XUserCheckPrivilege, 3) {
  const gaddr out = Arg(c, 2);
  const bool user0 = Arg(c, 0) == 0;
  if (out) Wr32(out, user0 ? 1 : 0);
  return user0 ? kErrorSuccess : kErrorNoSuchUser;
}

HLE_NAMED("xlive.dll", "#5264", XUserAreUsersFriends, 5) {
  if (gaddr r = Arg(c, 3)) Wr32(r, 0);
  return Finish(Arg(c, 4), kErrorSuccess);
}
HLE_NAMED("xlive.dll", "#5314", XUserMuteListQuery, 4) {  // (user, XUID, PBOOL)
  if (gaddr r = Arg(c, 3)) Wr32(r, 0);
  return 0;
}
HLE_NAMED("xlive.dll", "#5276", XUserSetProperty, 4) { return 0; }
HLE_NAMED("xlive.dll", "#5277", XUserSetContext, 3) { return 0; }
HLE_NAMED("xlive.dll", "#5292", XUserSetContextEx, 4) { return Finish(Arg(c, 3), kErrorSuccess); }
// XUSER_ACHIEVEMENT is {uint32 user, uint32 id}. With no handler, or the
// port's option off, this is the old success-and-discard.
HLE_NAMED("xlive.dll", "#5278", XUserWriteAchievements, 3) {
  const uint32_t n = uint32_t(Arg(c, 0));
  const gaddr list = Arg(c, 1);
  const AchievementHandler h = AchHandler();
  if (AchWrites(h) && list && n > 0 && n <= 64) {
    for (uint32_t i = 0; i < n; i++) {
      const uint32_t id = Rd32(list + i * 8 + 4);
      if (id) h.record_unlock(id);
    }
  } else if (n > 64) {
    WarnF("xlive: XUserWriteAchievements count %u left unread\n", n);
  }
  return Finish(Arg(c, 2), kErrorSuccess);
}

// (title, user, XUID xuid, flags, start, count, pcbBuffer, phEnum).
// XUID takes two stack slots, so start is argument 5.
HLE_NAMED("xlive.dll", "#5280", XUserCreateAchievementEnumerator, 9) {
  const uint32_t start = uint32_t(Arg(c, 5));
  const uint32_t count = uint32_t(Arg(c, 6));
  // A wild count is left as the old stand-in (the struct size, no rows).
  const AchievementHandler h = AchHandler();
  const bool on = AchEnums(h) && count <= 128;
  if (gaddr p = Arg(c, 7)) Wr32(p, on ? h.enum_buffer_bytes(count) : count * 36);
  const uint32_t handle = DummyHandle();
  if (gaddr p = Arg(c, 8)) Wr32(p, handle);
  if (on && handle) {
    std::lock_guard<std::mutex> l(g_mu);
    g_ach_enums[handle] = AchEnum{start, count, false};
  }
  return kErrorSuccess;
}

HLE_NAMED("xlive.dll", "#5281", XUserReadStats, 8) {
  const gaddr pcb = Arg(c, 5), results = Arg(c, 6), ov = Arg(c, 7);
  if (pcb && Rd32(pcb) == 0) {
    Wr32(pcb, 4);
    return Finish(ov, kErrorInsufficientBuffer);
  }
  if (results) Wr32(results, 0);
  return Finish(ov, kErrorSuccess);
}
HLE_NAMED("xlive.dll", "#5284", XUserCreateStatsEnumeratorByRank, 7) {
  if (gaddr p = Arg(c, 5)) Wr32(p, 0);
  if (gaddr p = Arg(c, 6)) Wr32(p, 0);
  return kErrorFunctionFailed;
}
HLE_NAMED("xlive.dll", "#5286", XUserCreateStatsEnumeratorByXuid, 8) {
  if (gaddr p = Arg(c, 6)) Wr32(p, 0);
  if (gaddr p = Arg(c, 7)) Wr32(p, 0);
  return kErrorFunctionFailed;
}
HLE_NAMED("xlive.dll", "#5312", XFriendsCreateEnumerator, 5) {
  if (gaddr p = Arg(c, 3)) Wr32(p, uint32_t(Arg(c, 2)) * 0xC4);  // XONLINE_FRIEND
  if (gaddr p = Arg(c, 4)) Wr32(p, DummyHandle());
  return kErrorSuccess;
}

// XUSER_READ_PROFILE_SETTING_RESULT { dwSettingsLen; pSettings } followed
// by the XUSER_PROFILE_SETTING array (40 bytes each: source @0, user @8,
// dwSettingId @16, XUSER_DATA @24 = {type @24, union @32}) and the data.
// Setting id bits: type 31..28, size 27..16, id 13..0.
HLE_NAMED("xlive.dll", "#5331", XUserReadProfileSettings, 7) {
  const uint32_t n = uint32_t(Arg(c, 2));
  const gaddr ids = Arg(c, 3), pcb = Arg(c, 4), res = Arg(c, 5), ov = Arg(c, 6);
  if (!pcb || (n && !ids)) return Finish(ov, kErrorInvalidParameter);
  uint32_t need = 8 + 40 * n;
  for (uint32_t i = 0; i < n; i++) need += (Rd32(ids + 4 * i) >> 16) & 0xFFF;
  if (Rd32(pcb) < need || !res) {
    Wr32(pcb, need);
    return Finish(ov, kErrorInsufficientBuffer, need);
  }
  std::memset(GPtr(res), 0, need);
  const gaddr settings = res + 8;
  Wr32(res + 0, n);
  Wr32(res + 4, settings);
  gaddr data = settings + 40 * n;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t sid = Rd32(ids + 4 * i);
    const uint32_t type = sid >> 28, size = (sid >> 16) & 0xFFF;
    const gaddr s = settings + 40 * i;
    Wr32(s + 0, 0);  // XSOURCE_NO_VALUE
    Wr32(s + 8, uint32_t(Arg(c, 1)));
    Wr32(s + 16, sid);
    Wr8(s + 24, uint8_t(type));
    const std::string path = TitleSettingPath(sid);
    if (type == 6 && !path.empty()) {  // XUSER_DATA_TYPE_BINARY
      if (FILE* f = std::fopen(path.c_str(), "rb")) {
        uint32_t len = 0;
        if (std::fread(&len, 4, 1, f) == 1) {
          len = std::min(len, size);
          len = uint32_t(std::fread(GPtr(data), 1, len, f));
          Wr32(s + 0, 2);  // XSOURCE_TITLE
          Wr32(s + 32, len);
          Wr32(s + 36, data);
        }
        std::fclose(f);
      }
    }
    data += size;
  }
  return Finish(ov, kErrorSuccess);
}

HLE_NAMED("xlive.dll", "#5337", XUserWriteProfileSettings, 4) {
  const uint32_t n = uint32_t(Arg(c, 1));
  const gaddr settings = Arg(c, 2), ov = Arg(c, 3);
  for (uint32_t i = 0; i < n; i++) {
    const gaddr s = settings + 40 * i;
    const uint32_t sid = Rd32(s + 16);
    const std::string path = TitleSettingPath(sid);
    if (sid >> 28 != 6 || path.empty()) continue;
    const uint32_t len = Rd32(s + 32);
    const gaddr bytes = Rd32(s + 36);
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
      std::fwrite(&len, 4, 1, f);
      if (len) std::fwrite(GPtr(bytes), 1, len, f);
      std::fclose(f);
    } else {
      WarnF("xlive: cannot write %s\n", path.c_str());
    }
  }
  return Finish(ov, kErrorSuccess);
}

// ---- sessions (system link only; the game exchanges the rest itself) -------

// XSESSION_INFO { XNKID sessionID; XNADDR hostAddress; XNKEY keyExchangeKey; }
HLE_NAMED("xlive.dll", "#5300", XSessionCreate, 8) {
  const uint32_t flags = uint32_t(Arg(c, 0));
  const gaddr nonce = Arg(c, 4), info = Arg(c, 5);
  if (flags & 1) {  // XSESSION_CREATE_HOST: a new session, hosted here
    if (info) {
      uint8_t* b = static_cast<uint8_t*>(GPtr(info));
      RandomBytes(b, 8);
      b[0] &= 0x0F;  // XNET_XNKID_SYSTEM_LINK
      WriteOwnXnAddr(info + 8);
      RandomBytes(b + 44, 16);
    }
    if (nonce) RandomBytes(static_cast<uint8_t*>(GPtr(nonce)), 8);
    NetLog("hosting a session (flags %x)\n", flags);
  } else if (info) {
    NetLog("joining a session hosted at %s (flags %x)\n", AddrText(Rd32(info + 8)).c_str(), flags);
  }
  if (gaddr p = Arg(c, 7)) Wr32(p, DummyHandle());
  return Finish(Arg(c, 6), kErrorSuccess);
}
HLE_NAMED("xlive.dll", "#5318", XSessionStart, 3) { return Finish(Arg(c, 2), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5332", XSessionEnd, 2) { return Finish(Arg(c, 1), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5330", XSessionDelete, 2) { return Finish(Arg(c, 1), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5329", XSessionFlushStats, 2) { return Finish(Arg(c, 1), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5317", XSessionWriteStats, 6) { return Finish(Arg(c, 5), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5322", XSessionModify, 5) { return Finish(Arg(c, 4), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5323", XSessionMigrateHost, 4) { return Finish(Arg(c, 3), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5325", XSessionLeaveLocal, 4) { return Finish(Arg(c, 3), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5336", XSessionLeaveRemote, 4) { return Finish(Arg(c, 3), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5326", XSessionJoinRemote, 5) { return Finish(Arg(c, 4), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5327", XSessionJoinLocal, 5) { return Finish(Arg(c, 4), kErrorSuccess); }
HLE_NAMED("xlive.dll", "#5319", XSessionSearchEx, 11) { return Finish(Arg(c, 10), kErrorFunctionFailed); }
HLE_NAMED("xlive.dll", "#5333", XSessionArbitrationRegister, 7) {  // (.., ULONGLONG nonce, ..)
  return Finish(Arg(c, 6), kErrorFunctionFailed);
}
HLE_NAMED("xlive.dll", "#5328", XSessionGetDetails, 4) {
  const gaddr pcb = Arg(c, 1), ov = Arg(c, 3);
  if (pcb) Wr32(pcb, 0);
  return Finish(ov, kErrorFunctionFailed);
}
HLE_NAMED("xlive.dll", "#5315", XInviteGetAcceptedInfo, 2) { return kErrorFunctionFailed; }
HLE_NAMED("xlive.dll", "#5316", XInviteSend, 5) { return Finish(Arg(c, 4), kErrorSuccess); }

// ---- strings, storage, content, marketplace ---------------------------------

// STRING_VERIFY_RESPONSE { WORD wNumStrings; HRESULT* pStringResult; }:
// every string passes.
HLE_NAMED("xlive.dll", "#5303", XStringVerify, 7) {
  const uint32_t n = uint32_t(Arg(c, 2));
  const gaddr res = Arg(c, 5), ov = Arg(c, 6);
  if (res) {
    Wr16(res, uint16_t(n));
    Wr32(res + 4, res + 8);
    for (uint32_t i = 0; i < n; i++) Wr32(res + 8 + 4 * i, 0);
  }
  return Finish(ov, kErrorSuccess);
}

HLE_NAMED("xlive.dll", "#5344", XStorageBuildServerPath, 7) {
  const gaddr out = Arg(c, 5), plen = Arg(c, 6);
  if (out) PutWStr(out, "");
  if (plen) Wr32(plen, 1);
  return kErrorFunctionFailed;
}
HLE_NAMED("xlive.dll", "#5345", XStorageDownloadToMemory, 7) {
  return Finish(Arg(c, 6), kErrorNotFound);
}
HLE_NAMED("xlive.dll", "#5305", XStorageUploadFromMemory, 5) {
  return Finish(Arg(c, 4), kErrorFunctionFailed);
}

// XTitleServerCreateEnumerator(pszServerInfo, cItems, pcbBuffer, phEnum).
// The list of title servers is empty: the enumerator exists, with the buffer
// size a caller needs for cItems rows (XTITLE_SERVER_INFO: address, flags and
// a 32-byte info string), and XEnumerate on it reports no more items. A title
// that treats a failed create as fatal would otherwise leave its state half
// set up.
HLE_NAMED("xlive.dll", "#5335", XTitleServerCreateEnumerator, 4) {
  if (gaddr p = Arg(c, 2)) Wr32(p, uint32_t(Arg(c, 1)) * 40);
  if (gaddr p = Arg(c, 3)) Wr32(p, DummyHandle());
  return kErrorSuccess;
}

// XLiveContentCreateEnumerator(cItems, pRetrievalInfo, pcbBuffer, phEnum).
HLE_NAMED("xlive.dll", "#5360", XLiveContentCreateEnumerator, 4) {
  if (gaddr p = Arg(c, 2)) Wr32(p, uint32_t(Arg(c, 0)) * 32);  // XCONTENT_DATA
  if (gaddr p = Arg(c, 3)) Wr32(p, DummyHandle());
  return kErrorSuccess;
}
HLE_NAMED("xlive.dll", "#5350", XLiveContentCreateAccessHandle, 7) {
  return Finish(Arg(c, 6), kErrorFunctionFailed);
}
HLE_NAMED("xlive.dll", "#5355", XLiveContentGetPath, 4) {
  return HresultFromWin32(kErrorInvalidParameter);  // no content is ever listed
}
HLE_NAMED("xlive.dll", "#5367", XContentGetMarketplaceCounts, 5) {
  if (gaddr r = Arg(c, 3)) std::memset(GPtr(r), 0, 8);
  return Finish(Arg(c, 4), kErrorSuccess);
}
HLE_NAMED("xlive.dll", "#5372", XMarketplaceCreateOfferEnumerator, 6) {
  if (gaddr p = Arg(c, 4)) Wr32(p, uint32_t(Arg(c, 3)) * 0x40);
  if (gaddr p = Arg(c, 5)) Wr32(p, DummyHandle());
  return kErrorSuccess;
}

}  // namespace recomp::hle
