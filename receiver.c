/*
 * receiver.c — jitter buffer + FEC reconstruction receiver
 *
 * Wire format:
 *   DATA  [0x01][seq:4][payload:160]                              165 B
 *   FEC   [0x02][base_seq:4][count:1][xor_payload:160]            166 B
 *
 * Key design decisions:
 *   - Slot stays populated (payload valid) even after being sent to the
 *     player, so a late-arriving FEC packet can still XOR against it.
 *     Slot is only evicted when a new seq needs the same slot AND the old
 *     seq is at least BUF_SLOTS frames behind playout_next.
 *   - try_fec treats sent/present frames equally as "payload available".
 *   - Playout thread sends immediately on arrival; last-chance FEC attempt
 *     at send_by = deadline - EARLY_S before giving up.
 */

#include <arpa/inet.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PAYLOAD_BYTES  160
#define FEC_N          2
#define BUF_SLOTS      512
#define POLL_NS        500000L
#define FRAME_MS_D     0.020
#define EARLY_S        0.005

#define TYPE_DATA      0x01
#define TYPE_FEC       0x02

#define EMPTY_SEQ      UINT32_MAX

typedef struct {
    uint8_t  payload[PAYLOAD_BYTES];
    uint32_t seq;
    int      present;      /* arrived, not yet sent */
    int      sent;         /* sent to player; payload still valid for FEC */
    double   arrive_time;
    int      via_fec;
} Slot;

static Slot              buf[BUF_SLOTS];
static pthread_mutex_t   mu = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t playout_next = 0;

/* diagnostics */
static int miss_a = 0, miss_b = 0, miss_c = 0, fec_recovered = 0;
#define HIST_BUCKETS 7
static int arrive_hist[HIST_BUCKETS];

#define FEC_STORE 256
typedef struct {
    uint32_t base_seq;
    uint8_t  count;
    uint8_t  xor_payload[PAYLOAD_BYTES];
    int      valid;
} FecEntry;
static FecEntry fec_store[FEC_STORE];

static double t0_s    = 0.0;
static double delay_s = 0.060;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* payload_available: true if slot has valid payload (present OR sent) */
static int payload_available(int idx, uint32_t seq)
{
    return buf[idx].seq == seq && (buf[idx].present || buf[idx].sent);
}

/* store_frame — called with mu held.
 * Evicts old occupant only if it is far enough behind the FEC window. */
static void store_frame(uint32_t seq, const uint8_t *payload, int via_fec)
{
    if ((int32_t)(seq - playout_next) < 0) return;
    int      idx = (int)(seq % BUF_SLOTS);
    uint32_t cur = buf[idx].seq;

    if (cur != EMPTY_SEQ && cur != seq) {
        /* evict only if old seq is well outside the FEC window */
        int32_t age = (int32_t)(playout_next - cur);
        if (age < (int32_t)(BUF_SLOTS / 2)) return;
    }
    if (cur == seq && buf[idx].present) return; /* duplicate */

    buf[idx].seq         = seq;
    buf[idx].present     = 1;
    buf[idx].sent        = 0;
    buf[idx].via_fec     = via_fec;
    buf[idx].arrive_time = now_s();
    memcpy(buf[idx].payload, payload, PAYLOAD_BYTES);
}

/* try_fec — called with mu held.
 * Frames that are present OR sent both count as "payload available" for XOR.
 * Only frames that are neither (truly missing) count toward mn. */
static void try_fec(uint32_t base_seq, uint8_t count, const uint8_t *xor_pay)
{
    int mk = -1, mn = 0;
    for (int k = 0; k < (int)count; k++) {
        uint32_t s   = base_seq + (uint32_t)k;
        int      idx = (int)(s % BUF_SLOTS);
        if (!payload_available(idx, s)) {
            mn++;
            mk = k;
        }
    }
    if (mn != 1) return;

    uint8_t rec[PAYLOAD_BYTES];
    memcpy(rec, xor_pay, PAYLOAD_BYTES);
    for (int k = 0; k < (int)count; k++) {
        if (k == mk) continue;
        uint32_t s   = base_seq + (uint32_t)k;
        int      idx = (int)(s % BUF_SLOTS);
        for (int b = 0; b < PAYLOAD_BYTES; b++)
            rec[b] ^= buf[idx].payload[b];
    }
    uint32_t rs = base_seq + (uint32_t)mk;
    store_frame(rs, rec, 1);
    fec_recovered++;
}

static void *recv_thread(void *arg)
{
    int     fd  = *(int *)arg;
    uint8_t pkt[1 + 4 + 4 + PAYLOAD_BYTES + PAYLOAD_BYTES + 8];

    for (;;) {
        ssize_t n = recvfrom(fd, pkt, sizeof pkt, 0, NULL, NULL);
        if (n < 5) continue;

        uint8_t  type = pkt[0];
        uint32_t seq, base_seq;

        pthread_mutex_lock(&mu);

        if (type == TYPE_DATA && n >= 1 + 4 + PAYLOAD_BYTES) {
            memcpy(&seq, pkt + 1, 4); seq = ntohl(seq);
            store_frame(seq, pkt + 5, 0);

        } else if (type == TYPE_FEC && n >= 1 + 4 + 1 + PAYLOAD_BYTES) {
            memcpy(&base_seq, pkt + 1, 4); base_seq = ntohl(base_seq);
            uint8_t        count = pkt[5];
            const uint8_t *xp   = pkt + 6;
            int fi = (int)((base_seq / FEC_N) % FEC_STORE);
            fec_store[fi].base_seq = base_seq;
            fec_store[fi].count    = count;
            fec_store[fi].valid    = 1;
            memcpy(fec_store[fi].xor_payload, xp, PAYLOAD_BYTES);
            try_fec(base_seq, count, xp);
        }

        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

static void do_send(int out_fd, struct sockaddr_in *player,
                    uint8_t *pkt, uint32_t seq, int idx)
{
    double ideal    = t0_s + seq * FRAME_MS_D;
    double delay_ms = (buf[idx].arrive_time - ideal) * 1000.0;
    int    bucket   = (int)(delay_ms / 10.0);
    if (bucket < 0) bucket = 0;
    if (bucket >= HIST_BUCKETS) bucket = HIST_BUCKETS - 1;
    arrive_hist[bucket]++;

    uint32_t sn = htonl(seq);
    memcpy(pkt,     &sn,              4);
    memcpy(pkt + 4, buf[idx].payload, PAYLOAD_BYTES);
    sendto(out_fd, pkt, 4 + PAYLOAD_BYTES, 0,
           (struct sockaddr *)player, sizeof *player);

    buf[idx].present = 0;
    buf[idx].sent    = 1;   /* keep payload for FEC, mark as sent */
}

static void *playout_thread(void *arg)
{
    int out_fd = *(int *)arg;
    struct sockaddr_in player = {0};
    player.sin_family      = AF_INET;
    player.sin_port        = htons(47020);
    player.sin_addr.s_addr = inet_addr("127.0.0.1");

    uint32_t next_seq = 0;
    uint8_t  pkt[4 + PAYLOAD_BYTES];

    for (;;) {
        double deadline = t0_s + delay_s + next_seq * FRAME_MS_D;
        double send_by  = deadline - EARLY_S;
        int    sent     = 0;

        for (;;) {
            pthread_mutex_lock(&mu);
            int idx = (int)(next_seq % BUF_SLOTS);
            if (buf[idx].present && buf[idx].seq == next_seq) {
                do_send(out_fd, &player, pkt, next_seq, idx);
                sent = 1;
            }
            pthread_mutex_unlock(&mu);
            if (sent) break;

            double rem = send_by - now_s();
            if (rem <= 0.0) {
                /* last-chance: try FEC reconstruction then send if recovered */
                pthread_mutex_lock(&mu);
                int idx2 = (int)(next_seq % BUF_SLOTS);
                if (!(buf[idx2].present && buf[idx2].seq == next_seq)) {
                    uint32_t grp = (next_seq / FEC_N) * FEC_N;
                    int fi = (int)((grp / FEC_N) % FEC_STORE);
                    if (fec_store[fi].valid && fec_store[fi].base_seq == grp)
                        try_fec(grp, fec_store[fi].count,
                                fec_store[fi].xor_payload);
                }
                if (buf[idx2].present && buf[idx2].seq == next_seq) {
                    do_send(out_fd, &player, pkt, next_seq, idx2);
                    sent = 1;
                } else {
                    /* genuine miss — classify */
                    if (buf[idx2].seq == next_seq && buf[idx2].sent)
                        miss_b++;   /* arrived but already sent (dup path) */
                    else
                        miss_a++;
                    /* don't clear slot — leave payload for FEC of other frames */
                }
                pthread_mutex_unlock(&mu);
                break;
            }

            long ns = (long)(rem * 1e9);
            if (ns > POLL_NS) ns = POLL_NS;
            struct timespec ts = { .tv_sec = 0, .tv_nsec = ns };
            nanosleep(&ts, NULL);
        }

        next_seq++;
        playout_next = next_seq;
    }
    return NULL;
}

static void write_diag(void)
{
    FILE *f = fopen("recv_diag.txt", "w");
    if (!f) return;
    fprintf(f, "=== RECEIVER DIAGNOSTICS ===\n");
    fprintf(f, "miss (a) never arrived / FEC failed : %d\n", miss_a);
    fprintf(f, "miss (b) arrived late               : %d\n", miss_b);
    fprintf(f, "miss (c) FEC late                   : %d\n", miss_c);
    fprintf(f, "fec_recovered (successful)          : %d\n", fec_recovered);
    fprintf(f, "arrival delay histogram (ms):\n");
    const char *labels[] = {"0-9","10-19","20-29","30-39","40-49","50-59","60+"};
    for (int i = 0; i < HIST_BUCKETS; i++)
        fprintf(f, "  %5s ms : %d\n", labels[i], arrive_hist[i]);
    fprintf(f, "============================\n");
    fclose(f);
}

int main(void)
{
    const char *env_t0  = getenv("T0");
    const char *env_dly = getenv("DELAY_MS");
    t0_s    = env_t0  ? atof(env_t0)  : now_s() + 1.5;
    delay_s = env_dly ? atof(env_dly) / 1000.0 : 0.060;

    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family      = AF_INET;
    in_addr.sin_port        = htons(47002);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47002"); return 1;
    }

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);

    for (int i = 0; i < BUF_SLOTS; i++) {
        buf[i].seq     = EMPTY_SEQ;
        buf[i].present = 0;
        buf[i].sent    = 0;
    }

    pthread_t rt, pt;
    pthread_create(&rt, NULL, recv_thread,    &in_fd);
    pthread_create(&pt, NULL, playout_thread, &out_fd);

    for (;;) {
        sleep(2);
        pthread_mutex_lock(&mu);
        write_diag();
        pthread_mutex_unlock(&mu);
    }
    return 0;
}
