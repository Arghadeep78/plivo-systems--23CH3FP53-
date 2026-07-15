// sender.cpp — Low-latency loss recovery over UDP.
//
// Reads 164-byte frames from the harness source on 47010 (4B BE seq + 160B
// payload), forwards each as a DATA packet to the relay on 47001, generates
// 2D XOR FEC (rows + columns, L=4 x D=2), and answers NACKs (from the relay
// on 47004) by retransmitting from a ring buffer.
//
// Wire protocol to the receiver (all through the relay):
//   DATA    0x01 + seq(4 BE) + payload(160)            = 165 B
//   ROW_FEC 0x02 + base_seq(4 BE) + xor payload(160)   = 165 B
//   COL_FEC 0x03 + base_seq(4 BE) + xor payload(160)   = 165 B
//   NACK    0x04 + count(1) + seq(4 BE)*count          (received, not sent)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

static const int PAYLOAD = 160;
static const int DATA_SZ = 1 + 4 + PAYLOAD;   // 165

static const int L = 4;            // row width
// Column depth. D=2 (default) recovers column losses fastest (col-FEC latency
// (D-1)*L*20ms = 80ms) → lowest valid playout delay: A=60ms, B=130ms.
// D=3 halves column-FEC bandwidth (1 col-parity per 3 frames vs per 2), so
// overhead drops ~1.83x→1.66x, but col-FEC latency rises to 160ms → B can only
// be graded at ~160ms. Pick D=2 to minimize delay (the score), D=3 for extra
// overhead headroom on harsher-than-seen profiles. Set via -DFEC_DEPTH=3.
#ifndef FEC_DEPTH
#define FEC_DEPTH 2
#endif
static const int D = FEC_DEPTH;    // column depth
static const int BLOCK = L * D;    // L*D frames per block
#ifndef ENABLE_COL
#define ENABLE_COL 1               // set 0 to drop column FEC (row-FEC + NACK only)
#endif

// harness / relay ports
static const uint16_t P_SOURCE_IN = 47010;  // bind: frames from source
static const uint16_t P_TO_RELAY  = 47001;  // sendto: media -> relay
static const uint16_t P_FEEDBACK  = 47004;  // bind: NACKs from relay

// ring buffer of sent payloads for retransmission
static const int RING = 8192;
static uint8_t ring[RING][PAYLOAD];
static bool    ring_have[RING];

// per-block XOR accumulators (rows and columns), reset on block boundary
static uint8_t row_acc[D][PAYLOAD];
static uint8_t col_acc[L][PAYLOAD];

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
    for (int i = 0; i < PAYLOAD / 8; i++) d[i] ^= s[i];  // 160 = 20*8
}

int main() {
    int in_fd  = make_sock(P_SOURCE_IN);
    int fb_fd  = make_sock(P_FEEDBACK);
    int out_fd = make_sock(0);
    if (in_fd < 0 || fb_fd < 0 || out_fd < 0) return 1;

    sockaddr_in relay{};
    relay.sin_family = AF_INET;
    relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    relay.sin_port = htons(P_TO_RELAY);

    uint8_t data_pkt[DATA_SZ];
    uint8_t rxbuf[65535];

    int maxfd = (in_fd > fb_fd ? in_fd : fb_fd) + 1;

    while (true) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(in_fd, &rfds);
        FD_SET(fb_fd, &rfds);
        timeval tv{1, 0};
        int r = select(maxfd, &rfds, nullptr, nullptr, &tv);
        if (r < 0) continue;

        // ---- frames from harness source ----
        if (FD_ISSET(in_fd, &rfds)) {
            for (;;) {
                ssize_t n = recv(in_fd, rxbuf, sizeof(rxbuf), MSG_DONTWAIT);
                if (n < 4 + PAYLOAD) break;  // done draining (or short pkt)
                uint32_t seq = ntohl(*(uint32_t*)rxbuf);
                const uint8_t* payload = rxbuf + 4;

                // build & send DATA immediately
                data_pkt[0] = 0x01;
                *(uint32_t*)(data_pkt + 1) = htonl(seq);
                memcpy(data_pkt + 5, payload, PAYLOAD);
                sendto(out_fd, data_pkt, DATA_SZ, 0, (sockaddr*)&relay, sizeof(relay));

                // store for retransmit
                int slot = seq % RING;
                memcpy(ring[slot], payload, PAYLOAD);
                ring_have[slot] = true;

                // FEC accumulation
                int pos = seq % BLOCK;
                int row = pos / L;
                int col = pos % L;
                if (pos == 0) {  // new block: clear accumulators
                    memset(row_acc, 0, sizeof(row_acc));
                    memset(col_acc, 0, sizeof(col_acc));
                }
                xor_into(row_acc[row], payload);
                xor_into(col_acc[col], payload);

                // row complete -> emit ROW_FEC (base = first frame of row)
                if (col == L - 1) {
                    uint8_t p[DATA_SZ];
                    p[0] = 0x02;
                    *(uint32_t*)(p + 1) = htonl(seq - (L - 1));
                    memcpy(p + 5, row_acc[row], PAYLOAD);
                    sendto(out_fd, p, DATA_SZ, 0, (sockaddr*)&relay, sizeof(relay));
                }
                // column complete (last row) -> emit COL_FEC (base = first of col)
                if (ENABLE_COL && row == D - 1) {
                    uint8_t p[DATA_SZ];
                    p[0] = 0x03;
                    *(uint32_t*)(p + 1) = htonl(seq - (D - 1) * L);
                    memcpy(p + 5, col_acc[col], PAYLOAD);
                    sendto(out_fd, p, DATA_SZ, 0, (sockaddr*)&relay, sizeof(relay));
                }
            }
        }

        // ---- NACKs from relay ----
        if (FD_ISSET(fb_fd, &rfds)) {
            for (;;) {
                ssize_t n = recv(fb_fd, rxbuf, sizeof(rxbuf), MSG_DONTWAIT);
                if (n < 2) break;
                if (rxbuf[0] != 0x04) continue;
                int count = rxbuf[1];
                if (n < 2 + 4 * count) continue;
                for (int k = 0; k < count; k++) {
                    uint32_t seq = ntohl(*(uint32_t*)(rxbuf + 2 + 4 * k));
                    int slot = seq % RING;
                    if (!ring_have[slot]) continue;
                    data_pkt[0] = 0x01;
                    *(uint32_t*)(data_pkt + 1) = htonl(seq);
                    memcpy(data_pkt + 5, ring[slot], PAYLOAD);
                    sendto(out_fd, data_pkt, DATA_SZ, 0,
                           (sockaddr*)&relay, sizeof(relay));
                }
            }
        }
    }
    return 0;
}
