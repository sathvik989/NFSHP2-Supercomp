// Network play by streamed state (LAN_PLAY_PLAN.md "Streamed cars"; the lead, 2026-12-21: each device runs its own race, the other players' cars are
// fed from their owners' devices; "a separate thread on the CPU just for network traffic"). Unlike lan_play.inc nothing here waits: a device sends
// its newest state to every other device (UDP, straight to each: a full mesh) and reads the newest one heard from each.
//   - stream::begin("<me>;<addr:port>;<addr:port>[;..]")   the devices in order, the same list on all; me = 1 ..
//   - stream::send(kind, data, bytes)                       to every other device, now (the game thread)
//   - stream::get(device, kind, out, max, &age_ms, &seq)    the newest of that kind heard from a device (0: none yet); its age since it arrived
// The receiving runs on its own thread: a packet is taken and stamped the moment it arrives, whatever the game thread is doing.
// A kind is a small number (0 .. kKinds - 1): each keeps its own newest packet, so a rare message is not lost under the stream of car states.

namespace stream {

constexpr int kDevices = 16, kKinds = 48, kMax = 1400;
constexpr std::uint32_t kMagic = 0x3153464Eu;  // "NFS1"
constexpr int kPing = 0xF0, kPong = 0xF1;        // (packet kinds of the session itself: the travel time)
// A bundle (2026-12-22, the lead's first race over Wi-Fi: 1400 small packets a second from the host, messages 150 - 300 ms on the way): what a
// picture sends goes out together, in as few packets as hold it (kMax bytes each), at flush() - a Wi-Fi link pays for every packet, not every byte.
// Its head: magic, from, kBundle, 0, 0, the sender's clock (ms, 32 bits); then records: kind, 0, bytes (16 bits), seq (32 bits), the data.
// The clock gives each state its TRUE age: the least (arrival - sender's clock) of the last seconds is the two clocks' difference (and the
// shortest way's time), so a packet held up on the way is known to be older - get()'s age counts from when it was sent, not from when it came.
constexpr int kBundle = 0xFE;
// Differences (the lead, 2026-12-22: "packet compression ... the same key"): a record may hold only what changed against an EARLIER record of its
// kind that every listening device is known to hold - the bytes XORed with it, the runs of zeros counted (zeros, bytes that follow, those bytes, ..).
// "Known to hold": every bundle is numbered, and each device tells in its own bundles the newest number it took from each other device with the 31
// before it as bits (a bundle with a record it could not rebuild is not told). The head after the clock: the bundle's number (32 bits), the count
// of those tellings, then each: device, number (32 bits), bits (32 bits). A record: kind, 1 if a difference, bytes (16 bits), seq (32 bits), then
// (a difference) the seq it is against (32 bits) and the runs. No earlier record all hold, or one more than kOld records back: the whole record.
constexpr int kHeld = 32, kOld = 24, kSentRing = 64, kItems = 96;

struct Slot {
    std::uint8_t data[kMax];
    int bytes = 0;
    std::uint32_t seq = 0;
    std::chrono::steady_clock::time_point at{};
};
struct Held {  // an earlier record of a kind, kept to build differences on / to rebuild them from
    std::uint32_t seq = 0;
    int bytes = 0;
    std::uint8_t data[kMax];
};
struct Sent {  // a bundle's records, to read the tellings by
    std::uint32_t no = 0;
    int n = 0;
    std::uint8_t kind[kItems];
    std::uint32_t seq[kItems];
};
struct Device {
    sockaddr_in to{};
    // Each device gets bundles of its own (2026-12-22, after a race of three - PC, Windows, the Mac on weak Wi-Fi: one slow device made the records
    // whole for all, 64 % of the bytes in place of 43 %): a difference is built on what THAT device holds, the bundles to it have numbers of their
    // own, and a device whose link is slow gets the states less often (thin: every 2nd or 3rd picture's - it shows the cars between them all the same).
    std::vector<Sent> sent_ring;          // kSentRing: the last bundles to it
    std::uint32_t bundle_no = 0;
    int thin = 1;
    double ping_recent = 0, ping_slow = 0;
    std::uint64_t wire_bytes = 0, bundles = 0, thinned = 0;
    std::uint64_t send_failed = 0;  // (the system would not take a packet for it: its own sending line full)
    // (2026-12-26, the Mac: macOS's Local Network permission refuses an ad-hoc signed app every packet to one machine - "No route to host" - and lets
    // its broadcasts through; the lobby works by them) a broadcast copy of what goes to this device, to its port on its network, while a packet to it
    // is refused or it has not shown for 1.5 s that it hears this one (its answers to the pings, its tellings of our bundles)
    sockaddr_in all{};                    // its network's broadcast address, its port
    std::int64_t hears_us_ms = 0;  // when it last showed it hears this device (steady clock, ms; 0: never; read and written through std::atomic_ref)
    std::uint64_t broadcast_copies = 0;
    bool told_broadcast = false;
    // (once needed, for the whole session: the Mac refuses packets to it from one machine as well - it heard us only by the copies, and when they
    // stopped on its first answer it went deaf again, the race never started there; 2026-12-26)
    bool keep_broadcast = false;  // (set and read on the sending thread)
    Slot slot[kKinds];
    std::vector<Held> held;               // kKinds x kHeld: what came from this device (made at begin, for the session's devices)
    std::uint32_t rx_no = 0, rx_bits = 0; // the newest bundle taken whole from it; bit i: bundle rx_no - i too
    bool rx_any = false;
    std::uint32_t told[kKinds] = {};      // the newest seq of each of OUR kinds it is known to hold (0: none)
    std::chrono::steady_clock::time_point heard{};
    bool joined = false;
    std::uint64_t packets = 0, late = 0;  // late: older than the newest already here (out of order)
    double offset[2] = {1e300, 1e300};    // the least (arrival - sender's clock), ms: this second's and the one before
    std::int64_t offset_second = 0;
    std::uint64_t pings = 0;              // the travel time there and back (kPing: answered by the receiving thread at once), ms
    double ping_sum = 0, ping_worst = 0, ping_last = 0;
    double apart[32] = {}, apart_ms[32] = {}, clock_apart = 0, clock_best = 0;  // its clock minus this one's, ms (the last 32 samples, their travel times; the one in use)
};
struct State {
    std::atomic<bool> on{false}, stop{false};
    int me = 0, count = 0, fd = -1;
    Device d[kDevices];
    std::mutex lock;
    std::thread thread;
    std::uint32_t seq[kKinds] = {};
    std::uint64_t sent = 0;
    struct Pending {
        std::uint8_t kind = 0;
        std::uint32_t seq = 0;
        int bytes = 0;
        std::uint8_t data[kMax];
    };
    std::vector<Pending> pending;         // kItems: this picture's records (the game thread's), made into each device's bundles at flush
    int pending_n = 0;
    std::uint64_t pictures = 0;
    std::vector<Held> held;               // kKinds x kHeld: what this device sent
    std::uint64_t raw_bytes = 0, wire_bytes = 0, whole = 0, differences = 0, lost_base = 0;
    // The sending has its own thread too (the lead, 2026-12-22: "a separate thread for network"): the game thread only hands a finished packet
    // over; a send held up by a busy Wi-Fi link then never holds up a picture. kQueue packets wait at most: the oldest goes when it is full.
    struct Packet {
        int bytes = 0, to = -1;  // (to: a device; under 0: every other one)
        std::uint8_t data[64 + 9 * kDevices + kMax + 16];
    };
    std::vector<Packet> queue;
    int queue_first = 0, queue_count = 0;
    std::mutex queue_lock;
    std::condition_variable queue_ready;
    std::thread sender;
    int send_errno = 0, send_bytes = 0;  // (the last refused send: the system's reason)
    std::int64_t start_ms = 0;  // (the session's start, steady clock ms)
    std::uint64_t queue_dropped = 0;
};
State &g = *new State;

constexpr int kQueue = 256;
// a finished packet to every other device, by the sending thread
void hand_over(const std::uint8_t *data, int bytes, int to = -1) {
    {
        std::lock_guard<std::mutex> hold(g.queue_lock);
        if (g.queue_count == kQueue) g.queue_first = (g.queue_first + 1) % kQueue, --g.queue_count, ++g.queue_dropped;
        State::Packet &p = g.queue[static_cast<std::size_t>((g.queue_first + g.queue_count) % kQueue)];
        p.bytes = bytes, p.to = to;
        std::memcpy(p.data, data, static_cast<std::size_t>(bytes));
        ++g.queue_count;
    }
    g.queue_ready.notify_one();
}
std::int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// a packet to device k: to it, and from when that is refused or it has shown no sign of hearing us two seconds into the session, a broadcast copy
// too, for the rest of the session (Device::all)
void send_one(int k, const std::uint8_t *data, int bytes) {
    Device &d = g.d[k];
    const bool refused = ps2::sock::send_to(g.fd, data, static_cast<std::size_t>(bytes), d.to) < 0;
    if (refused) ++d.send_failed, g.send_errno = ps2::sock::last_error(), g.send_bytes = bytes;
    const std::int64_t heard = std::atomic_ref<std::int64_t>(d.hears_us_ms).load(std::memory_order_relaxed);
    if (!d.all.sin_port) return;
    if (refused || (!heard && now_ms() - g.start_ms >= 2000)) d.keep_broadcast = true;  // (refused here, or two seconds in and it shows no sign of hearing us)
    if (!d.keep_broadcast) return;
    if (ps2::sock::send_to(g.fd, data, static_cast<std::size_t>(bytes), d.all) >= 0) {
        ++d.broadcast_copies;
        if (!d.told_broadcast) {
            d.told_broadcast = true;
            char at[INET_ADDRSTRLEN] = "?";
            inet_ntop(AF_INET, &d.all.sin_addr, at, sizeof at);
            std::fprintf(stderr, "[net] device %d: %s - its packets go as broadcasts too (%s:%u)\n", k + 1,
                         refused ? "a packet to it refused here" : "it does not hear this device yet", at, ntohs(d.all.sin_port));
        }
    }
}
void send_loop() {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    static State::Packet p;
    for (;;) {
        {
            std::unique_lock<std::mutex> hold(g.queue_lock);
            g.queue_ready.wait_for(hold, std::chrono::milliseconds(50), [] { return g.queue_count > 0 || g.stop.load(std::memory_order_relaxed); });
            if (!g.queue_count) {
                if (g.stop.load(std::memory_order_relaxed)) return;
                continue;
            }
            p = g.queue[static_cast<std::size_t>(g.queue_first)];
            g.queue_first = (g.queue_first + 1) % kQueue, --g.queue_count;
        }
        for (int k = 0; k < g.count; ++k)
            if (k != g.me && (p.to < 0 || p.to == k)) send_one(k, p.data, p.bytes);
    }
}

void receive_loop() {
    static std::uint8_t b[64 + 9 * kDevices + kMax + 16];
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);  // (as the game's own threads there: a thread with no class may wait on the slow cores)
#endif
    // (2026-12-25, the PC host + Mac guest race that never started: "waiting for other players" on both) what reaches this socket, every 2 s
    // while anything is odd or until the first bundle from every device: datagrams, from where, and why any is passed over
    std::uint64_t rx = 0, bad_magic = 0, bad_from = 0, short_ = 0, pings = 0, pongs = 0, bundles = 0;
    char last_from[INET_ADDRSTRLEN] = "-";
    int last_dev = -1;
    auto told = std::chrono::steady_clock::now();
    const auto tell = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now - told < std::chrono::seconds(2)) return;
        told = now;
        bool all = true;
        {
            std::lock_guard<std::mutex> hold(g.lock);
            for (int k = 0; k < g.count; ++k) all = all && (k == g.me || g.d[k].joined);
        }
        static int quiet_tells = 0;
        if (all && !bad_magic && !bad_from && ++quiet_tells > 3) return;
        std::uint64_t failed = 0;
        for (int k = 0; k < g.count; ++k) failed += g.d[k].send_failed;
        std::fprintf(stderr, "[net] the race socket (port %u, device %d of %d): %llu datagrams in (last from %s as device %d), %llu not ours (magic), %llu from "
                     "no device of the session / ourselves, %llu short; pings %llu, answers %llu, bundles %llu; sending refused %llu (the last: error %d %s, %d bytes, socket %d)\n",
                     ntohs(g.d[g.me].to.sin_port), g.me + 1, g.count, static_cast<unsigned long long>(rx), last_from, last_dev + 1,
                     static_cast<unsigned long long>(bad_magic), static_cast<unsigned long long>(bad_from), static_cast<unsigned long long>(short_),
                     static_cast<unsigned long long>(pings), static_cast<unsigned long long>(pongs), static_cast<unsigned long long>(bundles),
                     static_cast<unsigned long long>(failed), g.send_errno, g.send_errno ? std::strerror(g.send_errno) : "-", g.send_bytes, g.fd);
        for (int k = 0; k < g.count; ++k) {
            if (k == g.me) continue;
            char to[INET_ADDRSTRLEN] = "?";
            inet_ntop(AF_INET, &g.d[k].to.sin_addr, to, sizeof to);
            std::fprintf(stderr, "[net]   device %d: sent to %s:%u, %s\n", k + 1, to, ntohs(g.d[k].to.sin_port), g.d[k].joined ? "heard" : "NOT HEARD yet");
        }
    };
    while (!g.stop.load(std::memory_order_relaxed)) {
        tell();
        if (!ps2::sock::wait_readable(g.fd, 50)) continue;
        for (;;) {
            sockaddr_in who{};
            const long got = ps2::sock::receive(g.fd, b, sizeof b, &who);
            if (got < 0) break;
            ++rx;
            inet_ntop(AF_INET, &who.sin_addr, last_from, sizeof last_from);
            if (got < 12) { ++short_; continue; }
            std::uint32_t magic, seq;
            std::memcpy(&magic, b, 4), std::memcpy(&seq, b + 8, 4);
            const int from = b[4], kind = b[5];
            last_dev = from;
            if (magic != kMagic) { ++bad_magic; continue; }
            if (from >= g.count || from == g.me) { ++bad_from; continue; }
            if (kind == kPing) ++pings;
            else if (kind == kPong) ++pongs;
            else ++bundles;
            if (kind == kPing && got == 20) {  // answered at once, from this thread: the sender's stamp back to it
                b[4] = static_cast<std::uint8_t>(g.me), b[5] = static_cast<std::uint8_t>(kPong);
                // (with this device's clock: the asker works out how far the two clocks are apart - the race clock, clock_ms below)
                const std::int64_t mine = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                std::memcpy(b + 20, &mine, 8);
                send_one(from, b, 28);
                continue;
            }
            if (kind == kPong && got == 28) {
                std::atomic_ref<std::int64_t>(g.d[from].hears_us_ms).store(now_ms(), std::memory_order_relaxed);  // (it answered our ping: it hears us)
                std::int64_t then, theirs;
                std::memcpy(&then, b + 12, 8), std::memcpy(&theirs, b + 20, 8);
                const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                const double ms = static_cast<double>(now_ns - then) / 1e6;
                std::lock_guard<std::mutex> hold(g.lock);
                Device &d = g.d[from];
                // its clock minus this one's: its stamp was taken about half the travel time ago. The sample with the least travel time of the last 32
                // (3 seconds) is the truest; the figure in use follows it by at most 0.1 ms a sample, so the race clock never jumps
                d.apart[d.pings % 32] = static_cast<double>(theirs - now_ns) / 1e6 + ms * 0.5, d.apart_ms[d.pings % 32] = ms;
                {
                    int best = 0;
                    const int n = static_cast<int>(std::min<std::uint64_t>(d.pings + 1, 32));
                    for (int i = 1; i < n; ++i)
                        if (d.apart_ms[i] < d.apart_ms[best]) best = i;
                    d.clock_apart = d.pings < 8 ? d.apart[best] : d.clock_apart + std::clamp(d.apart[best] - d.clock_apart, -0.1, 0.1);
                    d.clock_best = d.apart_ms[best];
                }
                ++d.pings, d.ping_sum += ms, d.ping_worst = std::max(d.ping_worst, ms), d.ping_last = ms;
                d.ping_recent = d.pings == 1 ? ms : d.ping_recent + (std::min(ms, 1000.0) - d.ping_recent) * 0.25;
                // (what the thinning goes by: over about 15 seconds - a link that stands a moment every ten seconds, the Mac's Wi-Fi 2026-12-22,
                // switched it 60 times in five minutes by the quick one)
                d.ping_slow = d.pings == 1 ? ms : d.ping_slow + (std::min(ms, 1000.0) - d.ping_slow) * 0.033;
                continue;
            }
            if (kind != kBundle || got < 17) continue;
            const auto now_ = std::chrono::steady_clock::now();
            const double here = std::chrono::duration<double, std::milli>(now_.time_since_epoch()).count();
            std::lock_guard<std::mutex> hold(g.lock);
            Device &d = g.d[from];
            if (!d.joined) std::fprintf(stderr, "[net] device %d is here\n", from + 1);
            d.joined = true, d.heard = now_, ++d.packets;
            // when it was sent, by this device's clock (seq holds the sender's clock, ms, 32 bits: the difference is taken in 32 bits too)
            const double apart = static_cast<double>(static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::int64_t>(here)) - seq)) + (here - std::floor(here));
            if (const std::int64_t second = static_cast<std::int64_t>(here / 2000.0); second != d.offset_second)
                d.offset[1] = second == d.offset_second + 1 ? d.offset[0] : 1e300, d.offset[0] = 1e300, d.offset_second = second;
            d.offset[0] = std::min(d.offset[0], apart);
            const double late = std::clamp(apart - std::min(d.offset[0], d.offset[1]), 0.0, 5000.0);
            const auto sent_at = now_ - std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(late));
            std::uint32_t no;
            std::memcpy(&no, b + 12, 4);
            int at = 17 + 9 * b[16];
            // what the sender holds of OUR bundles: their records are now known to be there
            for (int i = 0; i < b[16] && 17 + 9 * (i + 1) <= static_cast<int>(got); ++i) {
                const std::uint8_t *t = b + 17 + 9 * i;
                if (t[0] != g.me) continue;
                std::atomic_ref<std::int64_t>(d.hears_us_ms).store(now_ms(), std::memory_order_relaxed);  // (it tells of our bundles: it hears us)
                std::uint32_t newest, bits;
                std::memcpy(&newest, t + 1, 4), std::memcpy(&bits, t + 5, 4);
                for (std::uint32_t k = 0; k < 32; ++k) {
                    if (!(bits & (1u << k))) continue;
                    if (d.sent_ring.empty()) break;
                    const Sent &o = d.sent_ring[(newest - k) % kSentRing];
                    if (o.no != newest - k || !o.n) continue;
                    for (int j = 0; j < o.n; ++j)
                        if (static_cast<std::int32_t>(o.seq[j] - d.told[o.kind[j]]) > 0 || !d.told[o.kind[j]]) d.told[o.kind[j]] = o.seq[j];
                }
            }
            bool all = true;
            static std::uint8_t whole[kMax];
            for (; at + 8 <= static_cast<int>(got);) {
                const int k = b[at], difference = b[at + 1], bytes = b[at + 2] | (b[at + 3] << 8);
                std::uint32_t n;
                std::memcpy(&n, b + at + 4, 4);
                at += 8;
                if (bytes > kMax || at + bytes > static_cast<int>(got)) break;
                const std::uint8_t *data = b + at;
                int size = bytes;
                at += bytes;
                if (k >= kKinds || d.held.empty()) continue;
                if (difference) {
                    std::uint32_t base;
                    if (bytes < 4) { all = false; continue; }
                    std::memcpy(&base, data, 4);
                    const Held *h = nullptr;
                    for (int i = 0; i < kHeld; ++i)
                        if (const Held &c = d.held[static_cast<std::size_t>(k * kHeld + i)]; c.seq == base && c.bytes) h = &c;
                    if (!h) {  // (it was built on a record that never came: the sender hears no telling of this bundle and builds on an older one)
                        all = false, ++g.lost_base;
                        continue;
                    }
                    std::memcpy(whole, h->data, static_cast<std::size_t>(h->bytes));
                    int o = 0;
                    bool good = true;
                    for (int i = 4; i + 2 <= bytes && good;) {
                        const int zeros = data[i], some = data[i + 1];
                        i += 2, o += zeros;
                        if (o + some > h->bytes || i + some > bytes) good = false;
                        else {
                            for (int j = 0; j < some; ++j) whole[o + j] ^= data[i + j];
                            o += some, i += some;
                        }
                    }
                    if (!good) { all = false; continue; }
                    data = whole, size = h->bytes;
                }
                Held &keep = d.held[static_cast<std::size_t>(k * kHeld) + n % kHeld];
                keep.seq = n, keep.bytes = size;
                std::memcpy(keep.data, data, static_cast<std::size_t>(size));
                Slot &s = d.slot[k];
                if (s.bytes && static_cast<std::int32_t>(n - s.seq) <= 0) ++d.late;
                else {
                    s.bytes = size, s.seq = n, s.at = sent_at;
                    std::memcpy(s.data, data, static_cast<std::size_t>(size));
                }
            }
            // this bundle among those taken whole from the device (told back in our own bundles)
            if (!d.rx_any) d.rx_any = true, d.rx_no = no, d.rx_bits = all ? 1u : 0u;
            else if (const std::int32_t ahead = static_cast<std::int32_t>(no - d.rx_no); ahead > 0)
                d.rx_bits = (ahead >= 32 ? 0u : d.rx_bits << ahead) | (all ? 1u : 0u), d.rx_no = no;
            else if (ahead > -32 && all) d.rx_bits |= 1u << static_cast<unsigned>(-ahead);
        }
    }
}

void end() {
    if (!g.on.load()) return;
    g.stop = true;
    g.queue_ready.notify_all();
    if (g.thread.joinable()) g.thread.join();
    if (g.sender.joinable()) g.sender.join();
    ps2::sock::shut(g.fd);
    std::uint64_t in = 0, late = 0;
    for (int k = 0; k < g.count; ++k) in += g.d[k].packets, late += g.d[k].late;
    for (int k = 0; k < g.count; ++k)
        if (g.d[k].pings)
            std::fprintf(stderr, "[net] device %d: the travel time there and back %.3f ms on average, %.3f at worst (%llu measured)\n", k + 1, g.d[k].ping_sum / static_cast<double>(g.d[k].pings),
                         g.d[k].ping_worst, static_cast<unsigned long long>(g.d[k].pings));
    std::fprintf(stderr, "[net] differences: %llu records as differences, %llu whole; %.1f MB of states went as %.1f MB on the wire (%.0f %%); %llu could not be rebuilt here\n",
                 static_cast<unsigned long long>(g.differences), static_cast<unsigned long long>(g.whole), static_cast<double>(g.raw_bytes) / 1e6,
                 static_cast<double>(g.wire_bytes) / 1e6 / std::max(1, g.count - 1), g.raw_bytes ? 100.0 * static_cast<double>(g.wire_bytes) / std::max(1, g.count - 1) / static_cast<double>(g.raw_bytes) : 0.0,
                 static_cast<unsigned long long>(g.lost_base));
    for (int k = 0; k < g.count; ++k)
        if (g.d[k].bundles)
            std::fprintf(stderr, "[net] to device %d: %llu packets, %.1f MB (%.0f kB a second of pictures); %llu pictures' states left out for its slow link; %llu packets the system did not take\n", k + 1,
                         static_cast<unsigned long long>(g.d[k].bundles), static_cast<double>(g.d[k].wire_bytes) / 1e6,
                         g.pictures ? static_cast<double>(g.d[k].wire_bytes) / 1e3 / (static_cast<double>(g.pictures) / 60.0) : 0.0, static_cast<unsigned long long>(g.d[k].thinned),
                         static_cast<unsigned long long>(g.d[k].send_failed));
    std::fprintf(stderr, "[net] the session is over: %llu packets sent, %llu heard (%llu out of order)\n", static_cast<unsigned long long>(g.sent),
                 static_cast<unsigned long long>(in), static_cast<unsigned long long>(late));
    g.fd = -1, g.on = false, g.stop = false;
}

bool begin(const std::string &spec) {
    if (g.on.load() || spec.empty()) return false;
    std::vector<std::string> parts;
    for (std::size_t at = 0; at <= spec.size();) {
        const std::size_t e = std::min(spec.find(';', at), spec.size());
        parts.push_back(spec.substr(at, e - at));
        at = e + 1;
    }
    g.me = std::atoi(parts[0].c_str()) - 1, g.count = static_cast<int>(parts.size()) - 1;
    if (g.count < 2 || g.count > kDevices || g.me < 0 || g.me >= g.count) {
        std::fprintf(stderr, "[net] \"%s\": not \"<me>;<addr:port>;<addr:port>[;..]\" with 2 - %d devices: no session\n", spec.c_str(), kDevices);
        return false;
    }
    for (int k = 0; k < g.count; ++k) {
        const std::string &a = parts[static_cast<std::size_t>(k) + 1];
        const std::size_t colon = a.rfind(':');
        g.d[k] = Device{};
        g.d[k].to.sin_family = AF_INET;
        if (colon == std::string::npos || inet_pton(AF_INET, a.substr(0, colon).c_str(), &g.d[k].to.sin_addr) != 1) {
            std::fprintf(stderr, "[net] \"%s\" is not an address:port: no session\n", a.c_str());
            return false;
        }
        g.d[k].to.sin_port = htons(static_cast<std::uint16_t>(std::atoi(a.c_str() + colon + 1)));
    }
    g.fd = ps2::sock::open_udp();
    sockaddr_in here{};
    here.sin_family = AF_INET, here.sin_addr.s_addr = htonl(INADDR_ANY), here.sin_port = g.d[g.me].to.sin_port;
    if (g.fd < 0 || ps2::sock::bind_to(g.fd, here) != 0) {
        std::fprintf(stderr, "[net] port %u cannot be opened (%s): no session\n", ntohs(here.sin_port), std::strerror(errno));
        if (g.fd >= 0) ps2::sock::shut(g.fd), g.fd = -1;
        return false;
    }
    const int room = 4 << 20;  // (a 16-player race's states for a slow moment: the Mac's own room is small)
    // (little room for sending: on a link that cannot keep up, a state that waits is a state too old - it is dropped at the socket instead)
    ps2::sock::option(g.fd, SOL_SOCKET, SO_RCVBUF, room), ps2::sock::option(g.fd, SOL_SOCKET, SO_SNDBUF, 256 << 10);
    ps2::sock::option(g.fd, SOL_SOCKET, SO_BROADCAST, 1);
    {   // each device's broadcast address: the broadcast of this machine's connection on its network (else its /24's)
        const std::vector<ps2::sock::Link> links = ps2::sock::links();
        for (int k = 0; k < g.count; ++k) {
            Device &d = g.d[k];
            d.all = sockaddr_in{};
            const std::uint32_t to = ntohl(d.to.sin_addr.s_addr);
            if (k == g.me || (to >> 24) == 127u) continue;
            std::uint32_t at = (to & 0xFFFFFF00u) | 0xFFu;
            for (const ps2::sock::Link &l : links) {
                const std::uint32_t own = ntohl(l.own.s_addr), b = ntohl(l.broadcast.s_addr);
                if (!b || b == 0xFFFFFFFFu) continue;
                const std::uint32_t host = (b ^ (b + 1u)) >> 1;  // (the broadcast's trailing ones: the host part)
                if (((to ^ own) & ~host) == 0) at = b;            // (the device is on this connection's network)
            }
            d.all.sin_family = AF_INET, d.all.sin_port = d.to.sin_port, d.all.sin_addr.s_addr = htonl(at);
        }
    }
    for (std::uint32_t &s : g.seq) s = 0;
    g.sent = 0, g.pending_n = 0, g.pictures = 0;
    g.pending.assign(static_cast<std::size_t>(kItems), State::Pending{});
    g.raw_bytes = g.wire_bytes = g.whole = g.differences = g.lost_base = 0;
    g.held.assign(static_cast<std::size_t>(kKinds * kHeld), Held{});
    for (int k = 0; k < kDevices; ++k) {
        Device &d = g.d[k];
        d.held.clear();
        if (k < g.count && k != g.me) d.held.assign(static_cast<std::size_t>(kKinds * kHeld), Held{});
        d.rx_any = false, d.rx_no = d.rx_bits = 0;
        d.sent_ring.clear();
        if (k < g.count && k != g.me) d.sent_ring.assign(static_cast<std::size_t>(kSentRing), Sent{});
        std::atomic_ref<std::int64_t>(d.hears_us_ms).store(0, std::memory_order_relaxed), d.broadcast_copies = 0, d.told_broadcast = d.keep_broadcast = false;
        d.bundle_no = 0, d.thin = 1, d.ping_recent = d.ping_slow = 0, d.send_failed = 0, d.wire_bytes = d.bundles = d.thinned = 0;
        for (std::uint32_t &t : d.told) t = 0;
        for (Slot &sl : d.slot) sl.bytes = 0, sl.seq = 0;
        d.joined = false, d.packets = d.late = d.pings = 0, d.ping_sum = d.ping_worst = 0, d.offset[0] = d.offset[1] = 1e300;
    }
    g.stop = false, g.on = true, g.start_ms = now_ms();
    g.queue.assign(static_cast<std::size_t>(kQueue), State::Packet{}), g.queue_first = g.queue_count = 0, g.queue_dropped = 0;
    g.thread = std::thread(receive_loop), g.sender = std::thread(send_loop);
    std::fprintf(stderr, "[net] a streamed session of %d devices, this one %d (port %u), its own thread for the network\n", g.count, g.me + 1, ntohs(here.sin_port));
    return true;
}

// a record against an earlier one: the bytes XORed, the runs of equal ones counted; the bytes it took (0: no gain)
int difference_of(const std::uint8_t *in, const Held &h, int bytes, std::uint32_t base, std::uint8_t *packed) {
    int o = 4;
    std::memcpy(packed, &base, 4);
    for (int i = 0; i < bytes && o < bytes;) {
        int zeros = 0, some = 0;
        while (i + zeros < bytes && zeros < 255 && in[i + zeros] == h.data[i + zeros]) ++zeros;
        i += zeros;
        // (the bytes that follow, to the next run of 3 or more equal ones)
        while (i + some < bytes && some < 255 &&
               !(in[i + some] == h.data[i + some] && i + some + 2 < bytes && in[i + some + 1] == h.data[i + some + 1] && in[i + some + 2] == h.data[i + some + 2]))
            ++some;
        if (!some && i < bytes && zeros < 255) break;
        packed[o] = static_cast<std::uint8_t>(zeros), packed[o + 1] = static_cast<std::uint8_t>(some);
        for (int j = 0; j < some; ++j) packed[o + 2 + j] = in[i + j] ^ h.data[i + j];
        o += 2 + some, i += some;
    }
    return o < bytes ? o : 0;
}

// this picture's records to every other device: bundles of its own for each
void flush() {
    if (!g.on.load() || !g.pending_n) return;
    static const bool plain = [] { const char *e = std::getenv("PS2_NET_WHOLE"); return e && *e == '1'; }();  // (every record whole: to compare)
    static const int thin_set = [] { const char *e = std::getenv("PS2_NET_THIN"); return e ? std::clamp(std::atoi(e), 0, 3) : -1; }();  // (0: never; 2, 3: always)
    static std::uint8_t datagram[64 + 9 * kDevices + kMax + 16], packed[kMax + 600];
    const std::uint32_t clock = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const auto now_ = std::chrono::steady_clock::now();
    ++g.pictures;
    for (int k = 0; k < g.count; ++k) {
        if (k == g.me) continue;
        std::lock_guard<std::mutex> hold(g.lock);
        Device &d = g.d[k];
        // a slow link (the travel time there and back, the last seconds'): every 2nd picture's states over 80 ms, every 3rd over 200; all again under 40
        int thin = d.thin;
        if (thin_set >= 0) thin = std::max(thin_set, 1);
        else thin = 1;  // (the redesign, 2026-12-22: never by the travel time there and back - it cut the healthy direction of a link whose other one stood)
        if (thin != d.thin) {
            std::fprintf(stderr, "[net] device %d: its link's travel time %.0f ms: %s\n", k + 1, d.ping_recent, thin == 1 ? "every picture's states to it again" : thin == 2 ? "every 2nd picture's states to it" : "every 3rd picture's states to it");
            d.thin = thin;
        }
        if (thin > 1 && (g.pictures + static_cast<std::uint64_t>(k)) % static_cast<std::uint64_t>(thin) != 0) {
            ++d.thinned;
            continue;
        }
        const bool listens = d.joined && now_ - d.heard <= std::chrono::milliseconds(1000);  // (gone quiet or not here yet: whole records)
        const int head = 17 + (d.rx_any ? 9 : 0);
        int bytes = head;
        Sent now;
        const auto close = [&] {
            const std::uint32_t no = ++d.bundle_no;
            std::memcpy(datagram, &kMagic, 4);
            datagram[4] = static_cast<std::uint8_t>(g.me), datagram[5] = static_cast<std::uint8_t>(kBundle), datagram[6] = datagram[7] = 0;
            std::memcpy(datagram + 8, &clock, 4), std::memcpy(datagram + 12, &no, 4);
            datagram[16] = d.rx_any ? 1 : 0;
            if (d.rx_any) datagram[17] = static_cast<std::uint8_t>(k), std::memcpy(datagram + 18, &d.rx_no, 4), std::memcpy(datagram + 22, &d.rx_bits, 4);
            now.no = no;
            if (!d.sent_ring.empty()) d.sent_ring[no % kSentRing] = now;
            hand_over(datagram, bytes, k);
            ++g.sent, ++d.bundles, d.wire_bytes += static_cast<std::uint64_t>(bytes), g.wire_bytes += static_cast<std::uint64_t>(bytes);
            bytes = head, now.n = 0;
        };
        for (int i = 0; i < g.pending_n; ++i) {
            const State::Pending &r = g.pending[static_cast<std::size_t>(i)];
            const std::uint8_t *data = r.data;
            int size = r.bytes;
            bool difference = false;  // (a small record - a car's 100 bytes - always goes whole: a lost packet then costs that step of it and nothing else)
            if (const std::uint32_t base = d.told[r.kind]; !plain && listens && base && r.bytes > 128 && r.seq - base <= static_cast<std::uint32_t>(kOld) && r.seq != base && !g.held.empty())
                if (const Held &c = g.held[static_cast<std::size_t>(r.kind * kHeld) + base % kHeld]; c.seq == base && c.bytes == r.bytes)
                    if (const int o = difference_of(r.data, c, r.bytes, base, packed)) difference = true, size = o, data = packed;
            if (bytes > head && bytes + 8 + size > head + kMax - 9 * kDevices) close();
            std::uint8_t *out = datagram + bytes;
            out[0] = r.kind, out[1] = difference ? 1 : 0, out[2] = static_cast<std::uint8_t>(size & 0xFF), out[3] = static_cast<std::uint8_t>(size >> 8);
            std::memcpy(out + 4, &r.seq, 4);
            std::memcpy(out + 8, data, static_cast<std::size_t>(size));
            bytes += 8 + size;
            now.kind[now.n] = r.kind, now.seq[now.n] = r.seq, ++now.n;
            ++(difference ? g.differences : g.whole);
        }
        if (now.n) close();
    }
    g.pending_n = 0;
    if (g.pictures % 3600 == 0) {
        std::fprintf(stderr, "[net] %llu pictures: %llu records as differences, %llu whole; %.1f MB of states as %.1f MB on the wire a device (%.0f %%); %llu not rebuilt here, %llu packets dropped before sending\n",
                     static_cast<unsigned long long>(g.pictures), static_cast<unsigned long long>(g.differences), static_cast<unsigned long long>(g.whole), static_cast<double>(g.raw_bytes) / 1e6,
                     static_cast<double>(g.wire_bytes) / 1e6 / std::max(1, g.count - 1),
                     g.raw_bytes ? 100.0 * static_cast<double>(g.wire_bytes) / std::max(1, g.count - 1) / static_cast<double>(g.raw_bytes) : 0.0,
                     static_cast<unsigned long long>(g.lost_base), static_cast<unsigned long long>(g.queue_dropped));
        for (int k = 0; k < g.count; ++k)
            if (k != g.me && g.d[k].bundles)
                std::fprintf(stderr, "[net]   to device %d: %.1f MB, travel time lately %.0f ms, %s\n", k + 1, static_cast<double>(g.d[k].wire_bytes) / 1e6, g.d[k].ping_recent,
                             g.d[k].thin == 1 ? "every picture's states" : g.d[k].thin == 2 ? "every 2nd picture's states" : "every 3rd picture's states");
    }
}

void send(int kind, const void *data, int bytes) {
    if (!g.on.load() || kind < 0 || kind >= kKinds || bytes < 0 || bytes > kMax - 9 * kDevices - 8) return;  // (a record and the bundle's head fit one packet)
    if (g.pending_n >= kItems) flush();
    const std::uint32_t seq = ++g.seq[kind];
    State::Pending &r = g.pending[static_cast<std::size_t>(g.pending_n++)];
    r.kind = static_cast<std::uint8_t>(kind), r.seq = seq, r.bytes = bytes;
    std::memcpy(r.data, data, static_cast<std::size_t>(bytes));
    if (!g.held.empty()) {
        std::lock_guard<std::mutex> hold(g.lock);  // (the tellings name these records from the receiving thread)
        Held &keep = g.held[static_cast<std::size_t>(kind * kHeld) + seq % kHeld];
        keep.seq = seq, keep.bytes = bytes;
        std::memcpy(keep.data, data, static_cast<std::size_t>(bytes));
    }
    g.raw_bytes += static_cast<std::uint64_t>(bytes);
    if (kind <= 1 && seq % 6 == 0) {  // ten times a second (with the car, and with "ready" at the start screens): the travel time to each device and its clock (answered by its receiving thread)
        std::uint8_t b[20];
        const std::int64_t stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        std::memcpy(b, &kMagic, 4);
        b[4] = static_cast<std::uint8_t>(g.me), b[5] = static_cast<std::uint8_t>(kPing), b[6] = b[7] = 0;
        std::memcpy(b + 8, &seq, 4);
        std::memcpy(b + 12, &stamp, 8);
        hand_over(b, 20);
    }
}
// The race clock: the first device's (the host's) steady clock, ms, as this device knows it (its own clock + how far the two are apart, from the
// pings). `sure`: at least 8 answers heard (the host itself: always).
double clock_ms(bool *sure) {
    const double mine = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) / 1e6;
    if (g.me == 0 || g.count < 1) {
        if (sure) *sure = true;
        return mine;
    }
    std::lock_guard<std::mutex> hold(g.lock);
    if (sure) *sure = g.d[0].pings >= 8;
    return mine + g.d[0].clock_apart;
}
// the travel time to a device and back, ms (the average, the worst); false: none measured yet
bool ping(int device, double *average, double *worst) {
    if (!g.on.load() || device < 0 || device >= g.count) return false;
    std::lock_guard<std::mutex> hold(g.lock);
    if (!g.d[device].pings) return false;
    *average = g.d[device].ping_sum / static_cast<double>(g.d[device].pings), *worst = g.d[device].ping_worst;
    return true;
}

int get(int device, int kind, void *out, int max, double *age_ms, std::uint32_t *seq) {
    if (!g.on.load() || device < 0 || device >= g.count || kind < 0 || kind >= kKinds) return 0;
    std::lock_guard<std::mutex> hold(g.lock);
    const Slot &s = g.d[device].slot[kind];
    if (!s.bytes) return 0;
    const int n = std::min(s.bytes, max);
    std::memcpy(out, s.data, static_cast<std::size_t>(n));
    if (age_ms) *age_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s.at).count();
    if (seq) *seq = s.seq;
    return n;
}
// the record `back` before the newest of that kind heard from a device (0: the newest; 0 bytes: not held)
int get_back(int device, int kind, int back, void *out, int max) {
    if (!g.on.load() || device < 0 || device >= g.count || kind < 0 || kind >= kKinds || back < 0 || back >= kHeld) return 0;
    std::lock_guard<std::mutex> hold(g.lock);
    const Device &d = g.d[device];
    const Slot &s = d.slot[kind];
    if (!s.bytes || d.held.empty()) return 0;
    const std::uint32_t seq = s.seq - static_cast<std::uint32_t>(back);
    const Held &h = d.held[static_cast<std::size_t>(kind * kHeld) + seq % kHeld];
    if (h.seq != seq || !h.bytes) return 0;
    const int n = std::min(h.bytes, max);
    std::memcpy(out, h.data, static_cast<std::size_t>(n));
    return n;
}
// how long since anything was heard from a device (ms; under 0: never)
double quiet_ms(int device) {
    if (!g.on.load() || device < 0 || device >= g.count) return -1.0;
    std::lock_guard<std::mutex> hold(g.lock);
    if (!g.d[device].joined) return -1.0;
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g.d[device].heard).count();
}

}  // namespace stream
