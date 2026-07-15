// receiver.cpp — Low-latency loss recovery over UDP (receive side).
//
// Binds 47002 (media from relay). Forwards recovered frames to the harness
// player on 47020 immediately on arrival/recovery (the player only checks
// first-arrival-before-deadline, so early delivery is always safe). Runs
// iterative 2D XOR FEC decoding (L=4 x D=2) and sends NACKs (to the relay on
// 47003) as a fallback for losses FEC cannot cover in time.
//
// Wire protocol (through the relay):
//   DATA    0x01 + seq(4 BE) + payload(160)            = 165 B
//   ROW_FEC 0x02 + base_seq(4 BE) + xor payload(160)   = 165 B
//   COL_FEC 0x03 + base_seq(4 BE) + xor payload(160)   = 165 B
//   NACK    0x04 + count(1) + seq(4 BE)*count          (sent to relay)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static const int PAYLOAD = 160;
static const int DATA_SZ = 1 + 4 + PAYLOAD;   // 165

static const int L = 4;
// Column depth — must match the sender. D=2 (default) = lowest delay;
// D=3 = lower overhead but higher delay. Set via -DFEC_DEPTH=3 on both.
#ifndef FEC_DEPTH
#define FEC_DEPTH 2
#endif
static const int D = FEC_DEPTH;

// NACK tuning: how many retries per seq, and how early (before deadline) to
// start requesting a retransmit. Wider window + more retries costs bandwidth
// but recovers frames FEC can't; both are safe when the overhead budget allows.
#ifndef NACK_MAX
#define NACK_MAX 2
#endif
#ifndef NACK_WINDOW_S
#define NACK_WINDOW_S 0.070
#endif

// ports
static const uint16_t P_FROM_RELAY = 47002;   // bind: media from relay
static const uint16_t P_TO_RELAY   = 47003;   // sendto: NACKs -> relay
static const uint16_t P_TO_PLAYER  = 47020;   // sendto: frames -> player

// --- frame store (indexed by seq, ring-modulo) ---
static const int RING = 1 << 20;              // 1,048,576 seq capacity
static const int RMASK = RING - 1;
static uint8_t  fr_data[RING][PAYLOAD];
static bool     fr_have[RING];                // payload known (arrived/recovered)
static bool     fr_delivered[RING];           // forwarded to player

// --- FEC entry store ---
// One entry per parity packet seen; holds the XOR payload and the member seqs.
struct Fec {
    uint32_t members[L > D ? L : D];  // member seqs (row: L, col: D)
    int      nmembers;
    uint8_t  parity[PAYLOAD];
    bool     used;                    // fully resolved, no longer useful
    bool     valid;
};
static const int FEC_CAP = 8192;
static Fec fec[FEC_CAP];
static int fec_n = 0;

// timing / config
static double t0 = 0, delay_s = 0, duration_s = 30;
static uint32_t n_frames = 0;

// NACK bookkeeping
static uint8_t  nack_count[RING];
static double   nack_last[RING];

// recovery attribution counters
static long c_clean = 0, c_row = 0, c_col = 0, c_nack = 0;

static uint32_t max_seq_seen = 0;
static bool     any_seen = false;
static uint32_t lowest_undelivered = 0;

// Recovery attribution — dumped on clean exit and on SIGTERM/SIGINT (run.py
// kills the receiver rather than letting it return, so the handler is what
// actually prints in a normal grading run).
static volatile sig_atomic_t stats_dumped = 0;
static void dump_stats() {
    if (stats_dumped) return;
    stats_dumped = 1;
    long total = c_clean + c_row + c_col + c_nack;
    long missed = (n_frames > (uint32_t)total) ? (long)n_frames - total : 0;
    fprintf(stderr,
        "[recv] frames=%u clean=%ld row=%ld col=%ld nack=%ld missed~=%ld\n",
        n_frames, c_clean, c_row, c_col, c_nack, missed);
    // write-safe on signal: fprintf to stderr is not strictly async-signal-safe
    // but is fine here since we exit immediately after.
    fflush(stderr);
}
static void on_signal(int) { dump_stats(); _exit(0); }

static double now_s() {
    timeval tv; gettimeofday(&tv, nullptr);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static int make_sock(uint16_t bind_port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return -1; }
    if (bind_port) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(bind_port);
        if (bind(fd, (sockaddr*)&a, sizeof(a)) < 0) { perror("bind"); return -1; }
    }
    return fd;
}

static inline void xor_into(uint8_t* dst, const uint8_t* src) {
    uint64_t* d = (uint64_t*)dst;
    const uint64_t* s = (const uint64_t*)src;
    for (int i = 0; i < PAYLOAD / 8; i++) d[i] ^= s[i];
}

static int out_fd;
static sockaddr_in player;

static void deliver(uint32_t seq) {
    int slot = seq & RMASK;
    if (fr_delivered[slot]) return;
    uint8_t pkt[4 + PAYLOAD];
    *(uint32_t*)pkt = htonl(seq);
    memcpy(pkt + 4, fr_data[slot], PAYLOAD);
    sendto(out_fd, pkt, sizeof(pkt), 0, (sockaddr*)&player, sizeof(player));
    fr_delivered[slot] = true;
}

// Store a payload for seq (from DATA or recovery). Returns true if newly known.
static bool store_frame(uint32_t seq, const uint8_t* payload) {
    int slot = seq & RMASK;
    if (fr_have[slot]) return false;
    memcpy(fr_data[slot], payload, PAYLOAD);
    fr_have[slot] = true;
    return true;
}

// Iterative decode: any FEC entry missing exactly one member can reconstruct
// it. Recovered frames may unblock other entries, so loop to a fixpoint.
static void decode() {
    bool changed = true;
    int passes = 0;
    while (changed && passes++ < 12) {
        changed = false;
        for (int e = 0; e < fec_n; e++) {
            Fec& f = fec[e];
            if (!f.valid || f.used) continue;
            int missing = 0; uint32_t miss_seq = 0;
            for (int m = 0; m < f.nmembers; m++) {
                if (!fr_have[f.members[m] & RMASK]) { missing++; miss_seq = f.members[m]; }
            }
            if (missing == 0) { f.used = true; continue; }
            if (missing != 1) continue;
            // reconstruct miss_seq = parity XOR (all present members)
            uint8_t recovered[PAYLOAD];
            memcpy(recovered, f.parity, PAYLOAD);
            for (int m = 0; m < f.nmembers; m++) {
                uint32_t s = f.members[m];
                if (s == miss_seq) continue;
                xor_into(recovered, fr_data[s & RMASK]);
            }
            if (store_frame(miss_seq, recovered)) {
                // is this parity a row (0x02) or col (0x03)? tagged via nmembers
                if (f.nmembers == L) c_row++; else c_col++;
                deliver(miss_seq);
                changed = true;
            }
            f.used = true;
        }
    }
}

static void add_fec(uint32_t base, bool is_row, const uint8_t* parity) {
    // compact out used entries if full
    if (fec_n >= FEC_CAP) {
        int w = 0;
        for (int i = 0; i < fec_n; i++)
            if (fec[i].valid && !fec[i].used) fec[w++] = fec[i];
        fec_n = w;
        if (fec_n >= FEC_CAP) fec_n = FEC_CAP - 1;  // last resort: overwrite
    }
    Fec& f = fec[fec_n++];
    f.valid = true; f.used = false;
    memcpy(f.parity, parity, PAYLOAD);
    if (is_row) {
        f.nmembers = L;
        for (int k = 0; k < L; k++) f.members[k] = base + k;
    } else {
        f.nmembers = D;
        for (int k = 0; k < D; k++) f.members[k] = base + k * L;
    }
}

// True if some covering parity entry could still reconstruct seq s by itself
// (it is the only missing member) — in that case NACK is wasteful.
static bool fec_recoverable(uint32_t s) {
    for (int e = 0; e < fec_n; e++) {
        Fec& f = fec[e];
        if (!f.valid || f.used) continue;
        bool covers = false;
        int missing = 0;
        for (int m = 0; m < f.nmembers; m++) {
            if (f.members[m] == s) covers = true;
            if (!fr_have[f.members[m] & RMASK]) missing++;
        }
        if (covers && missing == 1) return true;  // parity alone recovers s
    }
    return false;
}

static void send_nacks() {
    if (!any_seen) return;
    double now = now_s();
    // advance lowest_undelivered past delivered frames
    while (lowest_undelivered < n_frames &&
           fr_delivered[lowest_undelivered & RMASK])
        lowest_undelivered++;

    uint8_t pkt[2 + 4 * 16];
    int cnt = 0;
    sockaddr_in relay{};
    relay.sin_family = AF_INET;
    relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(P_TO_RELAY);

    // scan the confirmed-gap window: [lowest_undelivered, max_seq_seen)
    for (uint32_t s = lowest_undelivered; s < max_seq_seen; s++) {
        int slot = s & RMASK;
        if (fr_have[slot]) continue;            // already have it
        double deadline = t0 + delay_s + s * 0.020;
        if (deadline - now <= 0.030) continue;  // too late to bother (need RTT margin)
        if (nack_count[slot] >= NACK_MAX) continue;
        if (nack_last[slot] != 0 && now - nack_last[slot] < 0.035) continue;
        // give FEC first crack: only NACK once the frame is close to deadline.
        if (deadline - now > NACK_WINDOW_S) continue;
        // Skip if FEC can still recover s on its own: a covering parity that
        // is only missing s (missing==1 counting s) will reconstruct it with
        // no round trip. Only NACK when every covering parity is missing 2+.
        if (fec_recoverable(s)) continue;
        // queue it
        *(uint32_t*)(pkt + 2 + 4 * cnt) = htonl(s);
        nack_count[slot]++;
        nack_last[slot] = now;
        if (++cnt == 16) {
            pkt[0] = 0x04; pkt[1] = (uint8_t)cnt;
            sendto(out_fd, pkt, 2 + 4 * cnt, 0, (sockaddr*)&relay, sizeof(relay));
            cnt = 0;
        }
    }
    if (cnt > 0) {
        pkt[0] = 0x04; pkt[1] = (uint8_t)cnt;
        sendto(out_fd, pkt, 2 + 4 * cnt, 0, (sockaddr*)&relay, sizeof(relay));
    }
}

int main() {
    const char* e;
    if ((e = getenv("T0"))) t0 = atof(e);
    if ((e = getenv("DELAY_MS"))) delay_s = atof(e) / 1000.0;
    if ((e = getenv("DURATION_S"))) duration_s = atof(e);
    n_frames = (uint32_t)(duration_s * 1000.0 / 20.0);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    int in_fd = make_sock(P_FROM_RELAY);
    out_fd = make_sock(0);
    if (in_fd < 0 || out_fd < 0) return 1;

    player.sin_family = AF_INET;
    player.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    player.sin_port = htons(P_TO_PLAYER);

    uint8_t buf[65535];
    double last_nack = 0;

    while (true) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(in_fd, &rfds);
        timeval tv{0, 3000};  // 3 ms
        int r = select(in_fd + 1, &rfds, nullptr, nullptr, &tv);

        bool got_fec = false;
        if (r > 0 && FD_ISSET(in_fd, &rfds)) {
            for (;;) {
                ssize_t n = recv(in_fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n < 5) break;
                uint8_t type = buf[0];
                uint32_t seq = ntohl(*(uint32_t*)(buf + 1));

                if (type == 0x01 && n >= DATA_SZ) {
                    if (store_frame(seq, buf + 5)) {
                        // if we had already NACKed this seq, credit it to NACK
                        if (nack_count[seq & RMASK] > 0) c_nack++;
                        else c_clean++;
                        deliver(seq);
                    }
                    if (!any_seen || seq > max_seq_seen) max_seq_seen = seq;
                    any_seen = true;
                } else if (type == 0x02 && n >= DATA_SZ) {
                    add_fec(seq, /*is_row=*/true, buf + 5);
                    got_fec = true;
                    if (!any_seen || seq + (L - 1) > max_seq_seen)
                        max_seq_seen = seq + (L - 1);
                    any_seen = true;
                } else if (type == 0x03 && n >= DATA_SZ) {
                    add_fec(seq, /*is_row=*/false, buf + 5);
                    got_fec = true;
                    if (!any_seen || seq + (D - 1) * L > max_seq_seen)
                        max_seq_seen = seq + (D - 1) * L;
                    any_seen = true;
                }
            }
        }

        if (got_fec) decode();

        double now = now_s();
        if (now - last_nack >= 0.005) {   // rate-limit NACK scans to ~200 Hz
            send_nacks();
            last_nack = now;
        }

        // exit shortly after the last deadline
        if (any_seen && n_frames > 0) {
            double last_deadline = t0 + delay_s + (n_frames - 1) * 0.020;
            // exit just after the last deadline (nothing arriving later can
            // count) so we dump attribution before run.py SIGKILLs us.
            if (now > last_deadline + 0.3) break;
        }
    }

    dump_stats();
    return 0;
}
