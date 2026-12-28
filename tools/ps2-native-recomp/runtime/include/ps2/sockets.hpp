// UDP sockets for LAN play, the same calls on every platform (2026-12-22: the LAN code was written against Linux's sockets; the Mac and the PS5
// have the same ones, Windows has Winsock - other headers, other types, a start call, no fcntl / poll / getifaddrs).
//   start()                      once before anything else (Windows: WSAStartup); harmless to repeat
//   open_udp()                   a UDP socket that never waits (-1: none); shut(fd)
//   option(fd, level, name, v)   setsockopt with an int
//   send_to / receive            a datagram out / the next one in (under 0: none waiting)
//   wait_readable(fd, ms)        true when one is waiting
//   links()                      this machine's network connections (not its loopback): own address and broadcast address
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <cstdio>
#include <cstdlib>

// (H169, the toolkit's fault injection: scripts/dev.py fault) PS2_FAULT_LAN_DROP=<frame>: from that frame on this game's network is
// dead - nothing it sends leaves and what arrives is thrown away (a pulled cable; the other side just hears nothing). A test switch.
namespace ps2 {
std::uint64_t frame_count();
namespace sock {
inline bool fault_drop() {
    static const long long at = [] { const char *v = std::getenv("PS2_FAULT_LAN_DROP"); return v && *v ? std::atoll(v) : -1ll; }();
    if (at < 0 || ps2::frame_count() < static_cast<std::uint64_t>(at)) return false;
    static bool said = false;
    if (!said) said = true, std::fprintf(stderr, "[fault] PS2_FAULT_LAN_DROP: the network is dead from frame %llu on (a test)\n", static_cast<unsigned long long>(ps2::frame_count()));
    return true;
}
}
}

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace ps2::sock {

struct Link {
    in_addr own{}, broadcast{};
};

#ifdef _WIN32
inline void start() {
    static const bool once = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)once;
}
inline void shut(int fd) {
    if (fd >= 0) closesocket(static_cast<SOCKET>(fd));
}
inline int open_udp() {
    start();
    const SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return -1;
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    // (a UDP send to a port nobody listens on makes the NEXT receive fail with WSAECONNRESET on Windows: switched off)
    DWORD off = 0, got = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, nullptr, 0, &got, nullptr, nullptr);
    return static_cast<int>(s);
}
inline int option(int fd, int level, int name, int value) {
    return setsockopt(static_cast<SOCKET>(fd), level, name, reinterpret_cast<const char *>(&value), sizeof value);
}
inline int option(int fd, int level, int name, const void *value, int bytes) {
    return setsockopt(static_cast<SOCKET>(fd), level, name, static_cast<const char *>(value), bytes);
}
inline long send_to(int fd, const void *data, std::size_t bytes, const sockaddr_in &to) {
    if (fault_drop()) return static_cast<long>(bytes);  // (PS2_FAULT_LAN_DROP: it never leaves)
    return sendto(static_cast<SOCKET>(fd), static_cast<const char *>(data), static_cast<int>(bytes), 0, reinterpret_cast<const sockaddr *>(&to), sizeof to);
}
inline long receive_real(int fd, void *data, std::size_t bytes, sockaddr_in *from = nullptr) {
    int len = sizeof(sockaddr_in);
    const int got = recvfrom(static_cast<SOCKET>(fd), static_cast<char *>(data), static_cast<int>(bytes), 0, reinterpret_cast<sockaddr *>(from), from ? &len : nullptr);
    return got == SOCKET_ERROR ? -1 : got;
}
inline long receive(int fd, void *data, std::size_t bytes, sockaddr_in *from = nullptr) {
    const long got = receive_real(fd, data, bytes, from);
    return fault_drop() ? -1 : got;  // (PS2_FAULT_LAN_DROP: read and thrown away)
}
inline bool wait_readable(int fd, int ms) {
    WSAPOLLFD p{static_cast<SOCKET>(fd), POLLRDNORM, 0};
    return WSAPoll(&p, 1, ms) > 0;
}
inline int bind_to(int fd, const sockaddr_in &a) { return bind(static_cast<SOCKET>(fd), reinterpret_cast<const sockaddr *>(&a), sizeof a); }
inline int connect_to(int fd, const sockaddr_in &a) { return connect(static_cast<SOCKET>(fd), reinterpret_cast<const sockaddr *>(&a), sizeof a); }
inline bool own_name(int fd, sockaddr_in *a) {
    int len = sizeof *a;
    return getsockname(static_cast<SOCKET>(fd), reinterpret_cast<sockaddr *>(a), &len) == 0;
}
inline int last_error() { return WSAGetLastError(); }
inline std::vector<Link> links() {
    start();
    std::vector<Link> out;
    ULONG bytes = 32768;
    std::vector<unsigned char> room(bytes);
    auto *list = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(room.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, list, &bytes) != NO_ERROR) return out;
    for (const IP_ADAPTER_ADDRESSES *a = list; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (const IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            Link l{};
            l.own = reinterpret_cast<const sockaddr_in *>(u->Address.lpSockaddr)->sin_addr;
            const unsigned prefix = u->OnLinkPrefixLength;
            const std::uint32_t mask = prefix == 0 ? 0u : prefix >= 32 ? 0xFFFFFFFFu : ~((1u << (32u - prefix)) - 1u);
            if (prefix > 0 && prefix < 31) l.broadcast.s_addr = htonl(ntohl(l.own.s_addr) | ~mask);
            out.push_back(l);
        }
    }
    return out;
}
#elif defined(PS2_PLATFORM_PS5)
// The PS5 (2026-12-24, the lead's boot: LAN Play said "The network cannot be opened" - the lobby's first socket failed): a title
// switches its network on itself (sceNetInit, a memory pool: the SDK's samples/http2_get does both first; payloads run inside system
// processes where it is on already) and goes through libSceNet's own calls, as packaged homebrew does (etaHEN). The option numbers
// are BSD's on both sides (SOL_SOCKET 0xffff, SO_BROADCAST 0x20, SO_REUSEADDR 4, SO_REUSEPORT 0x200); non-blocking is an option
// (SO_NBIO). Every failure is written to the log with libSceNet's code, so a console boot tells the reason.
}  // namespace ps2::sock
extern "C" {
int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
int sceNetSocket(const char *name, int family, int type, int protocol);
int sceNetSocketClose(int s);
int sceNetSetsockopt(int s, int level, int name, const void *value, unsigned int bytes);
int sceNetBind(int s, const void *addr, unsigned int bytes);
int sceNetConnect(int s, const void *addr, unsigned int bytes);
int sceNetGetsockname(int s, void *addr, unsigned int *bytes);
int sceNetSendto(int s, const void *data, std::size_t bytes, int flags, const void *to, unsigned int to_bytes);
int sceNetRecvfrom(int s, void *data, std::size_t bytes, int flags, void *from, unsigned int *from_bytes);
int *sceNetErrnoLoc(void);
}
#include <cstdio>
#include <thread>
#include <chrono>
namespace ps2::sock {
inline void start() {
    static const bool once = [] {
        const int init = sceNetInit(), pool = sceNetPoolCreate("nfshp2_lan", 256 * 1024, 0);
        std::fprintf(stderr, "[lan] PS5 network: sceNetInit %d (0x%08X), pool %d (0x%08X)\n", init, static_cast<unsigned>(init), pool,
                     static_cast<unsigned>(pool));
        return true;
    }();
    (void)once;
}
inline int last_error() { const int *e = sceNetErrnoLoc(); return e ? *e : 0; }
inline sockaddr_in with_len(const sockaddr_in &a) { sockaddr_in b = a; b.sin_len = sizeof b; return b; }  // (BSD's sin_len: bind checks it)
inline void shut(int fd) {
    if (fd >= 0) sceNetSocketClose(fd);
}
inline int open_udp() {
    start();
    const int fd = sceNetSocket("nfshp2_lan", AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        std::fprintf(stderr, "[lan] PS5 network: sceNetSocket %d (0x%08X), errno %d\n", fd, static_cast<unsigned>(fd), last_error());
        return -1;
    }
    const int on = 1;
    if (const int r = sceNetSetsockopt(fd, SOL_SOCKET, 0x1200 /* SO_NBIO */, &on, sizeof on); r < 0)
        std::fprintf(stderr, "[lan] PS5 network: non-blocking %d (0x%08X)\n", r, static_cast<unsigned>(r));
    return fd;
}
inline int option(int fd, int level, int name, int value) {
    const int r = sceNetSetsockopt(fd, level, name, &value, sizeof value);
    if (r < 0) std::fprintf(stderr, "[lan] PS5 network: option %d/0x%X %d (0x%08X)\n", level, name, r, static_cast<unsigned>(r));
    return r < 0 ? -1 : 0;
}
inline int option(int fd, int level, int name, const void *value, int bytes) {
    return sceNetSetsockopt(fd, level, name, value, static_cast<unsigned>(bytes)) < 0 ? -1 : 0;
}
inline long send_to(int fd, const void *data, std::size_t bytes, const sockaddr_in &to) {
    if (fault_drop()) return static_cast<long>(bytes);  // (PS2_FAULT_LAN_DROP: it never leaves)
    const sockaddr_in a = with_len(to);
    const int r = sceNetSendto(fd, data, bytes, 0, &a, sizeof a);
    return r < 0 ? -1 : r;
}
inline long receive_real(int fd, void *data, std::size_t bytes, sockaddr_in *from = nullptr) {
    unsigned int len = sizeof(sockaddr_in);
    const int r = sceNetRecvfrom(fd, data, bytes, 0, from, from ? &len : nullptr);
    return r < 0 ? -1 : r;
}
inline long receive(int fd, void *data, std::size_t bytes, sockaddr_in *from = nullptr) {
    const long got = receive_real(fd, data, bytes, from);
    return fault_drop() ? -1 : got;  // (PS2_FAULT_LAN_DROP: read and thrown away)
}
inline bool wait_readable(int fd, int ms) {  // (no poll on libSceNet's ids: a peek every millisecond until one is waiting)
    unsigned char b;
    for (int waited = 0;; ++waited) {
        if (sceNetRecvfrom(fd, &b, 1, 0x2 /* MSG_PEEK */, nullptr, nullptr) >= 0) return true;
        if (waited >= ms) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
inline int bind_to(int fd, const sockaddr_in &a) {
    const sockaddr_in b = with_len(a);
    const int r = sceNetBind(fd, &b, sizeof b);
    if (r < 0) std::fprintf(stderr, "[lan] PS5 network: bind to port %d %d (0x%08X), errno %d\n", ntohs(a.sin_port), r, static_cast<unsigned>(r), last_error());
    return r < 0 ? -1 : 0;
}
inline int connect_to(int fd, const sockaddr_in &a) {
    const sockaddr_in b = with_len(a);
    return sceNetConnect(fd, &b, sizeof b) < 0 ? -1 : 0;
}
inline bool own_name(int fd, sockaddr_in *a) {
    unsigned int len = sizeof *a;
    return sceNetGetsockname(fd, a, &len) >= 0;
}
inline std::vector<Link> links() {  // (getifaddrs is the kernel's, not libSceNet's: the lobby's main address - a connected socket's own name - stands in when empty)
    std::vector<Link> out;
    ifaddrs *list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (const ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        Link l{};
        l.own = reinterpret_cast<const sockaddr_in *>(i->ifa_addr)->sin_addr;
        if ((i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr) l.broadcast = reinterpret_cast<const sockaddr_in *>(i->ifa_broadaddr)->sin_addr;
        out.push_back(l);
    }
    freeifaddrs(list);
    return out;
}
#else
inline void start() {}
inline void shut(int fd) {
    if (fd >= 0) close(fd);
}
inline int open_udp() {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}
inline int option(int fd, int level, int name, int value) { return setsockopt(fd, level, name, &value, sizeof value); }
inline int option(int fd, int level, int name, const void *value, int bytes) { return setsockopt(fd, level, name, value, static_cast<socklen_t>(bytes)); }
inline long send_to(int fd, const void *data, std::size_t bytes, const sockaddr_in &to) {
    if (fault_drop()) return static_cast<long>(bytes);  // (PS2_FAULT_LAN_DROP: it never leaves)
    return static_cast<long>(sendto(fd, data, bytes, 0, reinterpret_cast<const sockaddr *>(&to), sizeof to));
}
inline long receive_real(int fd, void *data, std::size_t bytes, sockaddr_in *from = nullptr) {
    socklen_t len = sizeof(sockaddr_in);
    return static_cast<long>(recvfrom(fd, data, bytes, 0, reinterpret_cast<sockaddr *>(from), from ? &len : nullptr));
}
inline long receive(int fd, void *data, std::size_t bytes, sockaddr_in *from = nullptr) {
    const long got = receive_real(fd, data, bytes, from);
    return fault_drop() ? -1 : got;  // (PS2_FAULT_LAN_DROP: read and thrown away)
}
inline bool wait_readable(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, ms) > 0;
}
inline int bind_to(int fd, const sockaddr_in &a) { return bind(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a); }
inline int connect_to(int fd, const sockaddr_in &a) { return connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a); }
inline bool own_name(int fd, sockaddr_in *a) {
    socklen_t len = sizeof *a;
    return getsockname(fd, reinterpret_cast<sockaddr *>(a), &len) == 0;
}
inline int last_error() { return errno; }
inline std::vector<Link> links() {
    std::vector<Link> out;
    ifaddrs *list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (const ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        Link l{};
        l.own = reinterpret_cast<const sockaddr_in *>(i->ifa_addr)->sin_addr;
        if ((i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr) l.broadcast = reinterpret_cast<const sockaddr_in *>(i->ifa_broadaddr)->sin_addr;
        out.push_back(l);
    }
    freeifaddrs(list);
    return out;
}
#endif

}  // namespace ps2::sock
