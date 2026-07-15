/*
 * sender.c — N=2 XOR FEC sender
 *
 * Ports:
 *   bind 47010  <- harness source (4-byte BE seq + 160-byte payload)
 *   send 47001  -> relay uplink
 *   bind 47004  <- feedback (reserved)
 *
 * Wire format (all fields big-endian):
 *   DATA  [0x01][seq:4][payload:160]              = 165 B
 *   FEC   [0x02][base_seq:4][count:1][xor:160]    = 166 B
 *
 * Overhead (N=2):
 *   Per 2 frames: 2*165 + 166 = 496 B  vs  2*160 = 320 B raw  => 1.55x
 *
 * Why N=2 fixes the protection-latency race:
 *   FEC for group [i, i+1] is sent right after frame i+1, i.e. at
 *   t0 + (i+1)*20ms.  Relay adds 10-40ms jitter => FEC arrives at
 *   t0 + i*20ms + 20ms + 10..40ms = t0 + i*20ms + 30..60ms.
 *   Frame i's deadline is t0 + i*20ms + delay_ms (60ms).
 *   So FEC arrives 0..30ms BEFORE the deadline — no more race.
 *   (N=4 sent FEC at t0+i*20ms+60ms+jitter, always at or past deadline.)
 */

#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define PAYLOAD_BYTES  160
#define FEC_N          2
#define TYPE_DATA      0x01
#define TYPE_FEC       0x02

static uint8_t  xor_accum[PAYLOAD_BYTES];
static uint32_t group_base  = 0;
static int      group_count = 0;

/* byte counters */
static uint64_t bytes_media = 0, bytes_header = 0,
                bytes_fec   = 0, bytes_total  = 0;

static void send_data(int fd, struct sockaddr_in *dst,
                      uint32_t seq, const uint8_t *payload)
{
    uint8_t buf[1 + 4 + PAYLOAD_BYTES];
    buf[0] = TYPE_DATA;
    uint32_t sn = htonl(seq);
    memcpy(buf + 1, &sn, 4);
    memcpy(buf + 5, payload, PAYLOAD_BYTES);
    sendto(fd, buf, sizeof buf, 0, (struct sockaddr *)dst, sizeof *dst);
    bytes_media  += PAYLOAD_BYTES;
    bytes_header += 5;
    bytes_total  += sizeof buf;
}

static void send_fec(int fd, struct sockaddr_in *dst,
                     uint32_t base_seq, uint8_t count)
{
    uint8_t buf[1 + 4 + 1 + PAYLOAD_BYTES];
    buf[0] = TYPE_FEC;
    uint32_t bn = htonl(base_seq);
    memcpy(buf + 1, &bn, 4);
    buf[5] = count;
    memcpy(buf + 6, xor_accum, PAYLOAD_BYTES);
    sendto(fd, buf, sizeof buf, 0, (struct sockaddr *)dst, sizeof *dst);
    bytes_fec   += sizeof buf;
    bytes_total += sizeof buf;
}

int main(void)
{
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family      = AF_INET;
    in_addr.sin_port        = htons(47010);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47010"); return 1;
    }

    int fb_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in fb_addr = {0};
    fb_addr.sin_family      = AF_INET;
    fb_addr.sin_port        = htons(47004);
    fb_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(fb_fd, (struct sockaddr *)&fb_addr, sizeof fb_addr) < 0) {
        perror("bind 47004"); return 1;
    }

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in relay = {0};
    relay.sin_family      = AF_INET;
    relay.sin_port        = htons(47001);
    relay.sin_addr.s_addr = inet_addr("127.0.0.1");

    memset(xor_accum, 0, PAYLOAD_BYTES);

    uint8_t harness_buf[4 + PAYLOAD_BYTES];

    for (;;) {
        ssize_t n = recvfrom(in_fd, harness_buf, sizeof harness_buf, 0, NULL, NULL);
        if (n < 4 + PAYLOAD_BYTES) continue;

        uint32_t seq;
        memcpy(&seq, harness_buf, 4);
        seq = ntohl(seq);
        const uint8_t *payload = harness_buf + 4;

        /* XOR into group accumulator */
        for (int b = 0; b < PAYLOAD_BYTES; b++)
            xor_accum[b] ^= payload[b];
        if (group_count == 0)
            group_base = seq;
        group_count++;

        send_data(out_fd, &relay, seq, payload);

        /* after every N frames, send FEC immediately */
        if (group_count == FEC_N) {
            send_fec(out_fd, &relay, group_base, (uint8_t)FEC_N);
            memset(xor_accum, 0, PAYLOAD_BYTES);
            group_count = 0;

            /* periodic byte breakdown flush */
            if (group_base % 200 == 0) {
                FILE *f = fopen("sender_diag.txt", "w");
                if (f) {
                    fprintf(f, "=== SENDER BYTE BREAKDOWN ===\n");
                    fprintf(f, "  media payload : %llu B  (%.1f%%)\n",
                            (unsigned long long)bytes_media,
                            100.0 * bytes_media  / bytes_total);
                    fprintf(f, "  data headers  : %llu B  (%.1f%%)\n",
                            (unsigned long long)bytes_header,
                            100.0 * bytes_header / bytes_total);
                    fprintf(f, "  FEC packets   : %llu B  (%.1f%%)\n",
                            (unsigned long long)bytes_fec,
                            100.0 * bytes_fec    / bytes_total);
                    fprintf(f, "  total sent    : %llu B\n",
                            (unsigned long long)bytes_total);
                    fprintf(f, "  overhead      : %.3fx\n",
                            (double)bytes_total / (bytes_media ? bytes_media : 1));
                    fprintf(f, "=============================\n");
                    fclose(f);
                }
            }
        }
    }
    return 0;
}
