// PSP ad-hoc networking: sceNet, sceNetAdhocctl (group), sceNetAdhocMatching
// (lobby) and sceNetAdhoc PDP/PTP sockets, carried over a small UDP relay
// (tools/adhoc_relay.py) or any reachable relay speaking its wire format.
//
// The relay groups clients by the game's ad-hoc group name and forwards their
// datagrams; the emulation below turns that into the PSP events and calls the
// game expects.
//
// Configuration: ms0/tkdr-net.cfg
//     relay=HOST:PORT          (default 127.0.0.1:24242)
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include "hle.h"

#define RELAY_DEFAULT_HOST "127.0.0.1"
#define RELAY_DEFAULT_PORT 24242

// relay wire format (see tools/adhoc_relay.py)
#define R_MAGIC "TKDR"
enum { R_REGISTER = 1, R_DATA = 2, R_MEMBERS = 0x81, R_DATA_OUT = 0x82 };

// channels inside a forwarded datagram
enum { CH_MATCHING = 1, CH_PDP = 2, CH_PTP = 3 };

static void netlog(const char *fn, Ctx *c) {
    fprintf(stderr, "net: %s(%08X, %08X, %08X, %08X) ra=%08X\n", fn, ARG(0), ARG(1), ARG(2), ARG(3), c->r[31]);
}

static uint64_t now_ms(void) { return hle_time_us() / 1000; }

// ---------------------------------------------------------------- transport

static int g_sock = -1;
static struct sockaddr_in g_relay;
static int g_net_ready;
static uint8_t g_my_mac[6];
static uint32_t g_cb_mem;  // guest buffer for callback arguments

static int mac_eq(const uint8_t *a, const uint8_t *b) { return memcmp(a, b, 6) == 0; }
static int mac_is_bcast(const uint8_t *a) {
    static const uint8_t b[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    return memcmp(a, b, 6) == 0;
}

// guest memory for callbacks: N slots of [mac 6][pad 2][opt 560]
#define CB_SLOTS 16
#define CB_SLOT_SIZE 568
static int g_cb_slot;

// Copy mac + opt data into the next guest slot; returns the guest address of
// the opt data (and sets *macptr to the mac's) or 0 if out of guest memory.
static uint32_t cb_alloc(const uint8_t *mac, const uint8_t *opt, int optlen, uint32_t *macptr) {
    if (!g_cb_mem) g_cb_mem = sysmem_alloc(CB_SLOTS * CB_SLOT_SIZE, 1, 0, 16);
    if (!g_cb_mem) {
        *macptr = 0;
        return 0;
    }
    int slot = g_cb_slot;
    g_cb_slot = (g_cb_slot + 1) % CB_SLOTS;
    uint32_t base = g_cb_mem + (uint32_t)slot * CB_SLOT_SIZE;
    uint8_t *dst = host(base);
    memset(dst, 0, CB_SLOT_SIZE);
    if (mac) memcpy(dst, mac, 6);
    int n = optlen;
    if (n > CB_SLOT_SIZE - 8) n = CB_SLOT_SIZE - 8;
    if (opt && n > 0) memcpy(dst + 8, opt, (size_t)n);
    *macptr = base;
    return base + 8;
}

// integer option from tkdr-net.cfg ("key=value"), e.g. "req_event=2"; -1 if absent
static int net_cfg_int(const char *key, int def) {
    FILE *f = fopen("tkdr-net.cfg", "r");
    int out = def;
    if (f) {
        char line[200];
        size_t klen = strlen(key);
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, key, klen) && line[klen] == '=') out = atoi(line + klen + 1);
        }
        fclose(f);
    }
    return out;
}

static void net_read_config(void) {
    char host[96] = RELAY_DEFAULT_HOST;
    int port = RELAY_DEFAULT_PORT;
    // tkdr-net.cfg in the data directory (next to image.bin), or in ms0/
    FILE *f = fopen("tkdr-net.cfg", "r");
    if (!f) f = fopen("ms0/tkdr-net.cfg", "r");
    if (f) {
        char line[160];
        while (fgets(line, sizeof line, f)) {
            char h[96];
            int p;
            if (sscanf(line, "relay=%95[^: \r\n]:%d", h, &p) == 2) {
                snprintf(host, sizeof host, "%s", h);
                port = p;
            }
        }
        fclose(f);
    }
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(host, ps, &hints, &ai) != 0 || !ai) {
        fprintf(stderr, "net: cannot resolve relay %s:%d\n", host, port);
        return;
    }
    memcpy(&g_relay, ai->ai_addr, sizeof g_relay);
    freeaddrinfo(ai);
    fprintf(stderr, "net: relay %s:%d\n", host, port);
}

static int net_open(void) {
    if (g_net_ready) return 0;
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0) {
        fprintf(stderr, "net: socket() failed: errno %d\n", errno);
        return -1;
    }
    fprintf(stderr, "net: udp socket fd %d\n", g_sock);
    int fl = fcntl(g_sock, F_GETFL, 0);
    fcntl(g_sock, F_SETFL, fl | O_NONBLOCK);
    net_read_config();
    // our "MAC": locally administered, random per run
    uint64_t r = (uint64_t)now_ms() * 0x9E3779B97F4A7C15ull ^ (uint64_t)(uintptr_t)&g_sock ^ ((uint64_t)getpid() << 32);
    for (int i = 0; i < 6; i++) {
        r ^= r >> 33;
        r *= 0xFF51AFD7ED558CCDull;
        g_my_mac[i] = (uint8_t)(r >> 56);
    }
    g_my_mac[0] = (uint8_t)((g_my_mac[0] & 0xFE) | 0x02);
    g_net_ready = 1;
    return 0;
}

static void relay_send_data(const uint8_t *group, const uint8_t *dst, const uint8_t *payload, int len) {
    if (g_sock < 0 || !g_net_ready) return;
    uint8_t buf[1600];
    if (len > (int)sizeof buf - 19) len = (int)sizeof buf - 19;
    memcpy(buf, R_MAGIC, 4);
    buf[4] = R_DATA;
    memcpy(buf + 5, group, 8);
    memcpy(buf + 13, dst, 6);
    memcpy(buf + 19, payload, (size_t)len);
    sendto(g_sock, buf, (size_t)len + 19, 0, (struct sockaddr *)&g_relay, sizeof g_relay);
}

static void relay_send_register(const uint8_t *group) {
    if (g_sock < 0 || !g_net_ready) return;
    uint8_t buf[24];
    memset(buf, 0, sizeof buf);
    memcpy(buf, R_MAGIC, 4);
    buf[4] = R_REGISTER;
    memcpy(buf + 5, group, 8);
    memcpy(buf + 13, g_my_mac, 6);
    sendto(g_sock, buf, 21, 0, (struct sockaddr *)&g_relay, sizeof g_relay);
}

// ---------------------------------------------------------------- sceNetAdhocctl

enum { CTL_DISCONNECTED = 0, CTL_CONNECTING = 1, CTL_CONNECTED = 2 };
// events: 0 error, 1 connected, 2 disconnected, 3 scan, 4 peer joined, 5 peer left

typedef struct {
    int used;
    uint8_t mac[6];
    char nick[128];
    uint32_t timestamp;
    uint64_t seen_ms;  // last time the relay listed this peer
} CtlPeer;

static int g_ctl_state;
static uint32_t g_ctl_handler, g_ctl_arg;
static uint8_t g_group[8];
static int g_group_active;
static CtlPeer g_peers[16];
static uint64_t g_next_register_ms, g_connect_deadline_ms;

static CtlPeer *peer_find(const uint8_t *mac) {
    for (int i = 0; i < 16; i++)
        if (g_peers[i].used && mac_eq(g_peers[i].mac, mac)) return &g_peers[i];
    return NULL;
}

static void ctl_event(int event) {
    if (g_ctl_handler) hle_queue_callback_sched(g_ctl_handler, (uint32_t)event, 0, g_ctl_arg, 0, 0);
}

static void ctl_on_members(const uint8_t *group, const uint8_t *macs, int count) {
    if (!g_group_active || memcmp(group, g_group, 8) != 0) return;
    uint64_t now = now_ms();
    // newly seen peers
    for (int k = 0; k < count; k++) {
        const uint8_t *m = macs + k * 6;
        if (mac_eq(m, g_my_mac)) continue;
        CtlPeer *p = peer_find(m);
        if (!p) {
            for (int i = 0; i < 16; i++)
                if (!g_peers[i].used) {
                    p = &g_peers[i];
                    break;
                }
            if (!p) continue;
            memset(p, 0, sizeof *p);
            p->used = 1;
            memcpy(p->mac, m, 6);
            snprintf(p->nick, sizeof p->nick, "TKDR-%02X%02X", m[4], m[5]);
            p->timestamp = (uint32_t)(now / 1000);
            p->seen_ms = now;
            if (g_ctl_state == CTL_CONNECTED) ctl_event(4);  // peer joined (queued after CONNECTED otherwise)
        } else {
            p->seen_ms = now;
        }
    }
    // peers that left (missing from this list)
    for (int i = 0; i < 16; i++) {
        CtlPeer *p = &g_peers[i];
        if (!p->used) continue;
        int present = 0;
        for (int k = 0; k < count; k++)
            if (mac_eq(macs + k * 6, p->mac)) present = 1;
        if (!present) {
            p->used = 0;
            if (g_ctl_state == CTL_CONNECTED) ctl_event(5);  // peer left
        }
    }
    if (g_ctl_state == CTL_CONNECTING) {
        g_ctl_state = CTL_CONNECTED;
        fprintf(stderr, "net: adhocctl connected to group %.8s (%d peer(s))\n", (const char *)g_group, count);
        ctl_event(1);  // connected
        for (int i = 0; i < 16; i++)
            if (g_peers[i].used) ctl_event(4);  // peer joined
    }
}

// ---------------------------------------------------------------- sceNetAdhocMatching

// guest events
enum { ME_HELLO = 0, ME_REQUEST = 1, ME_ACCEPT = 2, ME_REJECT = 3, ME_CANCEL = 4, ME_SELECTED = 5, ME_DISCONNECT = 6, ME_TIMEOUT = 7 };
// wire packet types (our own)
enum { MP_HELLO = 1, MP_REQUEST = 2, MP_ACCEPT = 3, MP_REJECT = 4, MP_CANCEL = 5, MP_BYE = 6 };

typedef struct {
    int used;
    uint8_t mac[6];
    int got_hello;     // we have seen its HELLO
    int got_request;   // it asked us (JOIN received)
    int we_requested;  // we asked it (SelectTarget sent JOIN)
    int established;   // accepted by both sides
} MPeer;

typedef struct {
    int used, id;
    int mode, max_peers, port, buf_size, hello_delay, hello_retry, ping_delay, ping_timeout;
    uint32_t callback;
    int started;
    uint8_t hello[560];
    int hello_len;
    MPeer peers[8];
    int npeers;
    uint64_t next_hello_ms;
    uint64_t last_peer_activity_ms;
} Matching;

static Matching g_match[2];
static int g_next_match_id = 1;

// ---------------------------------------------------------------- diagnostics
// tkdr-net.cfg: debug=1 dumps the game's lobby/peer state machine whenever it changes.
static int g_dbg = -1;
#define LOBBY_GLOBAL 0x08b812e4u  // 0x08b80000 + 4836 (decimal) in the game's callback
static int dbg_on(void) {
    if (g_dbg < 0) g_dbg = net_cfg_int("debug", 0);
    return g_dbg;
}

static void dbg_lobby(const char *why) {
    if (!dbg_on()) return;
    uint32_t L = mem_r32(LOBBY_GLOBAL);
    if (L < 0x08000000u) {
        fprintf(stderr, "net: dbg[%s] lobby ptr %08X\n", why, L);
        return;
    }
    int nslots = (int)mem_r32(L);
    if (nslots < 0 || nslots > 16) nslots = 16;
    fprintf(stderr, "net: dbg[%s] L=%08X n=%d act=%d selfst=%d l14228=%d l14232=%d l14236=%d l14244=%d cd=%d t=%d f17328=%d\n",
            why, L, (int)mem_r32(L), (int)mem_r32(L + 4), (int)mem_r32(L + 8), (int)mem_r32(L + 14228),
            (int)mem_r32(L + 14232), (int)mem_r8(L + 14236), (int)mem_r32(L + 14244), (int)mem_r32(L + 14248),
            (int)mem_r32(L + 14252), (int)mem_r8(L + 17328));
    for (int i = 0; i < nslots; i++) {
        uint32_t e = L + (uint32_t)i * 888u + 8u;
        if (!mem_r32(e + 876)) continue;
        fprintf(stderr, "net:   slot%d peer=%08X st=%d f4=%d f12=%d mac=%02X:%02X:%02X:%02X:%02X:%02X p732=%d p736=%d p738=%d\n",
                i, e, (int)mem_r32(e), (int)mem_r32(e + 4), (int)mem_r32(e + 12), mem_r8(e + 868), mem_r8(e + 869),
                mem_r8(e + 870), mem_r8(e + 871), mem_r8(e + 872), mem_r8(e + 873), (int)mem_r32(e + 732),
                (int)mem_r16(e + 736), (int)mem_r16(e + 738));
    }
    int np = (int)mem_r32(L + 17288), cap = (int)mem_r32(L + 17292);
    fprintf(stderr, "net:   pool n=%d cap=%d", np, cap);
    for (int i = 0; i < np && i < 4; i++) {
        uint32_t e = mem_r32(L + 17280u + (uint32_t)i * 4u);
        if (e < 0x08000000u) continue;
        uint32_t p = mem_r32(e + 1484u);
        fprintf(stderr, " e%d=%08X->peer %08X(st=%d f12=%d)", i, e, p, p >= 0x08000000u ? (int)mem_r32(p) : -1,
                p >= 0x08000000u ? (int)mem_r32(p + 12) : -1);
    }
    fprintf(stderr, "\n");
}

static Matching *match_by_id(int id) {
    for (int i = 0; i < 2; i++)
        if (g_match[i].used && g_match[i].id == id) return &g_match[i];
    return NULL;
}

static Matching *match_by_port(int port) {
    for (int i = 0; i < 2; i++)
        if (g_match[i].used && g_match[i].started && g_match[i].port == port) return &g_match[i];
    return NULL;
}

static MPeer *match_peer(Matching *m, const uint8_t *mac, int create) {
    for (int i = 0; i < m->npeers; i++)
        if (mac_eq(m->peers[i].mac, mac)) return &m->peers[i];
    if (!create || m->npeers >= 8 || m->npeers >= m->max_peers + 2) return NULL;
    MPeer *p = &m->peers[m->npeers++];
    memset(p, 0, sizeof *p);
    memcpy(p->mac, mac, 6);
    return p;
}

static void match_send(Matching *m, const uint8_t *dst, uint8_t type, const uint8_t *opt, int optlen) {
    if (!g_group_active) return;
    uint8_t buf[1300];
    if (optlen > (int)sizeof buf - 24) optlen = (int)sizeof buf - 24;
    buf[0] = CH_MATCHING;
    buf[1] = (uint8_t)(m->port & 0xFF);
    buf[2] = (uint8_t)(m->port >> 8);
    buf[3] = buf[1];
    buf[4] = buf[2];
    buf[5] = type;
    buf[6] = (uint8_t)(optlen & 0xFF);
    buf[7] = (uint8_t)(optlen >> 8);
    if (optlen > 0 && opt) memcpy(buf + 8, opt, (size_t)optlen);
    relay_send_data(g_group, dst, buf, 8 + optlen);
}

// Matching callbacks are delivered from the matching library's own thread on a
// PSP, never synchronously inside SelectTarget/CancelTarget. Deliver them a few
// milliseconds later so the game finishes the state change it does right after
// the API call (the accepter sets its own state to 7 after SelectTarget returns,
// and the ESTABLISHED callback then moves it to 10).
#define MEVQ 64
#define MEV_DELAY_MS 120
typedef struct {
    Matching *m;
    int id;
    int event;
    uint8_t mac[6];
    int optlen;
    uint8_t opt[CB_SLOT_SIZE - 8];
    uint64_t due_ms;
} PendingMatchEvent;
static PendingMatchEvent g_mevq[MEVQ];
static int g_mevq_head, g_mevq_n;

static void match_event(Matching *m, int event, const uint8_t *mac, const uint8_t *opt, int optlen) {
    if (!m->callback) return;
    if (g_mevq_n >= MEVQ) {
        fprintf(stderr, "net: matching event queue full, dropping event %d\n", event);
        return;
    }
    if (optlen > (int)sizeof g_mevq[0].opt) optlen = (int)sizeof g_mevq[0].opt;
    int slot = (g_mevq_head + g_mevq_n) % MEVQ;
    PendingMatchEvent *e = &g_mevq[slot];
    e->m = m;
    e->id = m->id;
    e->event = event;
    memcpy(e->mac, mac, 6);
    e->optlen = optlen;
    if (opt && optlen > 0) memcpy(e->opt, opt, (size_t)optlen);
    e->due_ms = now_ms() + MEV_DELAY_MS;
    g_mevq_n++;
}

static void match_deliver_due(uint64_t now) {
    while (g_mevq_n > 0) {
        PendingMatchEvent *e = &g_mevq[g_mevq_head];
        if (now < e->due_ms) break;
        if (!e->m->used || e->m->id != e->id || !e->m->callback) {
            g_mevq_head = (g_mevq_head + 1) % MEVQ;
            g_mevq_n--;
            continue;
        }
        uint32_t macptr = 0;
        uint32_t optptr = cb_alloc(e->mac, e->optlen ? e->opt : NULL, e->optlen, &macptr);
        fprintf(stderr, "net: matching %d event %d mac %02X:%02X:%02X:%02X:%02X:%02X optlen %d\n", e->m->id,
                e->event, e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5], e->optlen);
        hle_queue_callback_sched(e->m->callback, (uint32_t)e->m->id, (uint32_t)e->event, macptr,
                                 (uint32_t)e->optlen, optptr);
        g_mevq_head = (g_mevq_head + 1) % MEVQ;
        g_mevq_n--;
    }
}

// d points at the matching packet: [type][optlen u16][opt...]
static void match_on_packet(const uint8_t *src, int port, const uint8_t *d, int len) {
    if (len < 3) return;
    Matching *m = match_by_port(port);
    if (!m) return;
    uint8_t type = d[0];
    int optlen = d[1] | (d[2] << 8);
    const uint8_t *opt = d + 3;
    if (len - 3 < optlen) optlen = len - 3;
    m->last_peer_activity_ms = now_ms();
    MPeer *p = match_peer(m, src, 1);
    switch (type) {
    case MP_HELLO:
        if (p && optlen > 0) {
            // guest event 1: the game's "opponent hello (216-byte data)" event; it creates
            // the peer the first time and just counts repeats afterwards
            if (!p->got_hello) match_send(m, src, MP_HELLO, m->hello, m->hello_len);  // let them learn us too
            p->got_hello = 1;
            match_event(m, 1, src, opt, optlen);
        }
        break;
    case MP_REQUEST:  // JOIN: they want to play us -> EVENT_REQUEST(2)
        if (p) p->got_request = 1;
        if (dbg_on()) {
            fprintf(stderr, "net: JOIN optlen=%d opt=", optlen);
            for (int i = 0; i < optlen && i < 16; i++) fprintf(stderr, "%02X", opt[i]);
            fprintf(stderr, "\n");
            dbg_lobby("on JOIN");
        }
        match_event(m, 2, src, opt, optlen);
        break;
    case MP_ACCEPT:   // they accepted our request -> EVENT_ACCEPT(6), then EVENT_ESTABLISHED(7)
        if (p) {
            p->we_requested = 0;
            p->established = 1;
        }
        if (dbg_on()) {
            fprintf(stderr, "net: ACCEPT optlen=%d opt=", optlen);
            for (int i = 0; i < optlen && i < 16; i++) fprintf(stderr, "%02X", opt[i]);
            fprintf(stderr, "\n");
            dbg_lobby("on ACCEPT");
        }
        match_event(m, 6, src, opt, optlen);
        match_event(m, 7, src, NULL, 0);
        break;
    case MP_CANCEL:   // refusal / cancel / leave, depending on the state
        if (p) {
            if (p->we_requested) {         // our request was denied -> EVENT_REJECT(4)
                p->we_requested = 0;
                match_event(m, 4, src, opt, optlen);
            } else if (p->established) {    // partner left -> EVENT_LEFT(3)
                p->established = 0;
                match_event(m, 3, src, opt, optlen);
            } else if (p->got_request) {   // they withdrew their request -> EVENT_CANCEL(5)
                p->got_request = 0;
                match_event(m, 5, src, opt, optlen);
            }
        }
        break;
    case MP_BYE:      // EVENT_DISCONNECT(10)
        if (p) memset(p, 0, sizeof *p);
        match_event(m, 10, src, opt, optlen);
        break;
    }
}

// ---------------------------------------------------------------- receive path

static void pdp_on_data(const uint8_t *src, uint16_t sport, uint16_t dport, const uint8_t *d, int len);
static void ptp_on_packet(const uint8_t *src, uint16_t sport, uint16_t dport, const uint8_t *d, int len);
static void ptp_tick(uint64_t now);

static void net_on_datagram(const uint8_t *p, int n) {
    if (n < 7 || memcmp(p, R_MAGIC, 4) != 0) return;
    if (p[4] == R_MEMBERS && n >= 15) {
        const uint8_t *group = p + 5;
        int count = p[13] | (p[14] << 8);
        if (n < 15 + count * 6) return;
        ctl_on_members(group, p + 15, count);
    } else if (p[4] == R_DATA_OUT && n >= 11) {
        const uint8_t *src = p + 5, *payload = p + 11;
        int plen = n - 11;
        if (plen < 5) return;
        if (mac_eq(src, g_my_mac)) return;
        int sport = payload[1] | (payload[2] << 8);
        switch (payload[0]) {
        case CH_MATCHING: match_on_packet(src, sport, payload + 5, plen - 5); break;
        case CH_PDP: pdp_on_data(src, (uint16_t)sport, (uint16_t)(payload[3] | (payload[4] << 8)), payload + 5, plen - 5); break;
        case CH_PTP: ptp_on_packet(src, (uint16_t)sport, (uint16_t)(payload[3] | (payload[4] << 8)), payload + 5, plen - 5); break;
        }
    }
}

static void net_drain_socket(void) {
    if (g_sock < 0) return;
    uint8_t buf[2048];
    for (;;) {
        ssize_t n = recvfrom(g_sock, buf, sizeof buf, 0, NULL, NULL);
        if (n <= 0) break;
        net_on_datagram(buf, (int)n);
    }
}

// Called by the scheduler (thread.c, reschedule) with the big lock held.
void net_poll_events(void) {
    if (!g_net_ready) return;
    uint64_t now = now_ms();
    if (g_group_active && now >= g_next_register_ms) {
        relay_send_register(g_group);
        g_next_register_ms = now + 400;
    }
    net_drain_socket();
    ptp_tick(now);
    match_deliver_due(now);
    if (dbg_on()) {
        static uint32_t last[8];
        static uint64_t last_ms;
        uint32_t L = mem_r32(LOBBY_GLOBAL);
        uint32_t cur[8] = {L, L >= 0x08000000u ? mem_r32(L + 8) : 0, L >= 0x08000000u ? mem_r32(L + 14228) : 0,
                           L >= 0x08000000u ? mem_r32(L + 14248) : 0, L >= 0x08000000u ? mem_r32(L + 14244) : 0,
                           L >= 0x08000000u ? mem_r32(L + 14252) : 0, L >= 0x08000000u ? mem_r8(L + 17328) : 0,
                           L >= 0x08000000u ? mem_r32(L + 896) : 0, L >= 0x08000000u ? mem_r32(L + 896 + 876) : 0};
        if ((memcmp(cur, last, sizeof cur) != 0 && now >= last_ms + 40) || now >= last_ms + 1000) {
            memcpy(last, cur, sizeof cur);
            last_ms = now;
            fprintf(stderr, "net: dbgpoll L=%08X direct=%08X self=%d cd=%d\n", L, mem_r32(0x08b7ccb0u),
                    L >= 0x08000000u ? (int)mem_r32(L + 8) : -1, L >= 0x08000000u ? (int)mem_r32(L + 14248) : -1);
            dbg_lobby("poll");
        }
    }
    // connect timeout
    if (g_ctl_state == CTL_CONNECTING && now > g_connect_deadline_ms) {
        fprintf(stderr, "net: adhocctl connect to group %.8s timed out (no relay)\n", (const char *)g_group);
        g_ctl_state = CTL_DISCONNECTED;
        g_group_active = 0;
        ctl_event(0);  // error
    }
    // matching: periodic HELLO
    for (int i = 0; i < 2; i++) {
        Matching *m = &g_match[i];
        if (!m->used || !m->started) continue;
        if (now >= m->next_hello_ms) {
            static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
            match_send(m, bcast, MP_HELLO, m->hello, m->hello_len);
            int period = m->hello_delay / 1000;  // helloDelay is in microseconds
            if (period < 300) period = 300;
            if (period > 1000) period = 1000;
            m->next_hello_ms = now + (uint64_t)period;
        }
    }
}

// ---------------------------------------------------------------- sceNet

void sceNetInit(Ctx *c) {
    netlog("sceNetInit", c);
    net_open();
    RET(0);
}
void sceNetTerm(Ctx *c) { netlog("sceNetTerm", c); RET(0); }
void sceNetFreeThreadinfo(Ctx *c) { netlog("sceNetFreeThreadinfo", c); RET(0); }
void sceNetGetLocalEtherAddr(Ctx *c) {
    netlog("sceNetGetLocalEtherAddr", c);
    if (net_open() == 0 && ARG(0)) memcpy(host(ARG(0)), g_my_mac, 6);
    RET(0);
}

// ---------------------------------------------------------------- sceNetInet / sceNetApctl

void sceNetInetInit(Ctx *c) { netlog("sceNetInetInit", c); RET(0); }
void sceNetInetTerm(Ctx *c) { netlog("sceNetInetTerm", c); RET(0); }
void sceNetApctlInit(Ctx *c) { netlog("sceNetApctlInit", c); RET(0); }
void sceNetApctlTerm(Ctx *c) { netlog("sceNetApctlTerm", c); RET(0); }
void sceNetApctlAddHandler(Ctx *c) { netlog("sceNetApctlAddHandler", c); RET(0); }
void sceNetApctlDelHandler(Ctx *c) { netlog("sceNetApctlDelHandler", c); RET(0); }
void sceNetApctlDisconnect(Ctx *c) { netlog("sceNetApctlDisconnect", c); RET(0); }

void sceNetAdhocInit(Ctx *c) { netlog("sceNetAdhocInit", c); RET(0); }
void sceNetAdhocTerm(Ctx *c) { netlog("sceNetAdhocTerm", c); RET(0); }

// ---------------------------------------------------------------- sceNetAdhoc PDP/PTP

// PSP ad-hoc error codes (SCE_NET_ADHOC_ERROR_*)
#define ADHOC_ERR_INVALID_SOCKET_ID 0x80410701u
#define ADHOC_ERR_INVALID_ADDR 0x80410702u
#define ADHOC_ERR_INVALID_PORT 0x80410703u
#define ADHOC_ERR_INVALID_DATALEN 0x80410705u
#define ADHOC_ERR_WOULD_BLOCK 0x80410709u
#define ADHOC_ERR_PORT_IN_USE 0x8041070au
#define ADHOC_ERR_NOT_CONNECTED 0x8041070bu
#define ADHOC_ERR_INVALID_ARG 0x80410711u
#define ADHOC_ERR_TIMEOUT 0x80410715u
#define ADHOC_F_NONBLOCK 0x0001

// The recompiler's HLE call wrappers pass the 5th+ arguments in r8..r11
// (see the generated wrappers for the PTP/PDP imports), not on the stack.
#define SARG(n) ARG(4 + (n))

// channel payload: [ch][srcport u16][dstport u16][body...]
static void chan_send(const uint8_t *dst, uint8_t ch, uint16_t sport, uint16_t dport, const uint8_t *body,
                      int blen) {
    uint8_t buf[1560];
    if (blen > (int)sizeof buf - 5) blen = (int)sizeof buf - 5;
    buf[0] = ch;
    buf[1] = (uint8_t)(sport & 0xFF);
    buf[2] = (uint8_t)(sport >> 8);
    buf[3] = (uint8_t)(dport & 0xFF);
    buf[4] = (uint8_t)(dport >> 8);
    if (blen > 0) memcpy(buf + 5, body, (size_t)blen);
    relay_send_data(g_group, dst, buf, 5 + blen);
}

// ---------------------------------------------------------------- PDP (datagram sockets)

#define PDP_MAX 4
#define PDP_QSZ 16
typedef struct {
    int used;
    uint16_t port;
    struct {
        uint8_t smac[6];
        uint16_t sport;
        int len;
    } q[PDP_QSZ];
    uint8_t qd[PDP_QSZ][1500];
    int qh, qn;
} PdpSock;
static PdpSock g_pdp[PDP_MAX];

static void pdp_on_data(const uint8_t *src, uint16_t sport, uint16_t dport, const uint8_t *d, int len) {
    for (int i = 0; i < PDP_MAX; i++) {
        PdpSock *s = &g_pdp[i];
        if (!s->used || s->port != dport) continue;
        if (s->qn >= PDP_QSZ) return;  // queue full: drop (datagrams are unreliable)
        int slot = (s->qh + s->qn) % PDP_QSZ;
        memcpy(s->q[slot].smac, src, 6);
        s->q[slot].sport = sport;
        if (len > 1500) len = 1500;
        s->q[slot].len = len;
        memcpy(s->qd[slot], d, (size_t)len);
        s->qn++;
        return;
    }
}

void sceNetAdhocPdpCreate(Ctx *c) {
    netlog("sceNetAdhocPdpCreate", c);
    uint16_t port = (uint16_t)(ARG(1) & 0xFFFF);
    if (port == 0) {
        RET(ADHOC_ERR_INVALID_PORT);
        return;
    }
    for (int i = 0; i < PDP_MAX; i++) {
        if (g_pdp[i].used && g_pdp[i].port == port) {
            RET(ADHOC_ERR_PORT_IN_USE);
            return;
        }
    }
    for (int i = 0; i < PDP_MAX; i++)
        if (!g_pdp[i].used) {
            memset(&g_pdp[i], 0, sizeof g_pdp[i]);
            g_pdp[i].used = 1;
            g_pdp[i].port = port;
            RET((uint32_t)(i + 1));
            return;
        }
    RET(ADHOC_ERR_PORT_IN_USE);
}
void sceNetAdhocPdpDelete(Ctx *c) {
    netlog("sceNetAdhocPdpDelete", c);
    int id = (int)ARG(0);
    if (id < 1 || id > PDP_MAX || !g_pdp[id - 1].used) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    g_pdp[id - 1].used = 0;
    RET(0);
}
void sceNetAdhocPdpSend(Ctx *c) {
    netlog("sceNetAdhocPdpSend", c);
    int id = (int)ARG(0);
    const uint8_t *dmac = ARG(1) ? (const uint8_t *)host(ARG(1)) : NULL;
    uint16_t dport = (uint16_t)(ARG(2) & 0xFFFF);
    uint32_t data = ARG(3);
    int len = (int)SARG(0);
    if (id < 1 || id > PDP_MAX || !g_pdp[id - 1].used) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    if (!dmac || !data || len < 0) {
        RET(ADHOC_ERR_INVALID_ARG);
        return;
    }
    if (len > 1500) len = 1500;
    chan_send(dmac, CH_PDP, g_pdp[id - 1].port, dport, host(data), len);
    RET(0);
}
void sceNetAdhocPdpRecv(Ctx *c) {
    static uint64_t last_log;
    if (now_ms() >= last_log + 2000) {
        last_log = now_ms();
        netlog("sceNetAdhocPdpRecv", c);
    }
    int id = (int)ARG(0);
    uint32_t macout = ARG(1), portout = ARG(2), data = ARG(3);
    uint32_t lenptr = SARG(0), timeout = SARG(1);
    int flag = (int)SARG(2);
    if (id < 1 || id > PDP_MAX || !g_pdp[id - 1].used) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    PdpSock *s = &g_pdp[id - 1];
    uint64_t deadline = timeout ? hle_time_us() + timeout : 0;
    for (;;) {
        if (s->qn > 0) {
            int slot = s->qh;
            if (macout) memcpy(host(macout), s->q[slot].smac, 6);
            if (portout) mem_w16(portout, s->q[slot].sport);
            int want = lenptr ? (int)mem_r32(lenptr) : 0;
            int n = s->q[slot].len < want ? s->q[slot].len : want;
            if (n > 0 && data) memcpy(host(data), s->qd[slot], (size_t)n);
            if (lenptr) mem_w32(lenptr, (uint32_t)n);
            s->qh = (s->qh + 1) % PDP_QSZ;
            s->qn--;
            RET(0);
            return;
        }
        if (flag & ADHOC_F_NONBLOCK) {
            RET(ADHOC_ERR_WOULD_BLOCK);
            return;
        }
        if (deadline && hle_time_us() >= deadline) {
            RET(ADHOC_ERR_TIMEOUT);
            return;
        }
        thread_delay(c, 1000, 0);  // yields to the other guest threads (pumps the network)
    }
}

// ---------------------------------------------------------------- PTP (reliable byte stream)

#define PTP_MAX 8
#define PTP_SBUF 16384
#define PTP_RBUF 32768
#define PTP_MSS 1000
enum { PTP_UNUSED = 0, PTP_LISTEN = 1, PTP_SYN_SENT = 2, PTP_SYN_RCVD = 3, PTP_ESTABLISHED = 4, PTP_CLOSED = 5 };
enum { PTPT_SYN = 1, PTPT_SYNACK = 2, PTPT_ACK = 3, PTPT_DATA = 4, PTPT_FIN = 5 };

typedef struct {
    int used, state;
    uint8_t pmac[6];
    uint16_t lport, pport;
    uint32_t sseq;  // next byte sequence number to send (unacked bytes start at sseq - sck)
    int sck;        // unacked bytes in sbuf[0..sck)
    uint8_t *sbuf;
    int rlen;       // unread bytes in rbuf[0..rlen)
    uint8_t *rbuf;
    uint32_t rack;  // next expected sequence number from the peer
    int need_ack;
    uint64_t last_tx_ms, rexmit_ms;
    int tries;
    int listener;  // child socket: index of its listening socket (-1: none / already accepted)
    int backlog, pending[4], npending;  // listening socket: established children waiting for Accept
} PtpSock;
static PtpSock g_ptp[PTP_MAX];
static uint32_t g_ptp_isn = 0x12340000u;

static PtpSock *ptp_get(int id) {
    if (id < 1 || id > PTP_MAX) return NULL;
    PtpSock *s = &g_ptp[id - 1];
    return s->used ? s : NULL;
}

static uint16_t ptp_ephemeral_port(void) {
    static uint16_t next = 0x5000;
    for (int k = 0; k < 2000; k++) {
        next = (uint16_t)(next == 0xFEFF ? 0x5000 : next + 1);
        int clash = 0;
        for (int i = 0; i < PTP_MAX; i++)
            if (g_ptp[i].used && g_ptp[i].lport == next) clash = 1;
        if (!clash) return next;
    }
    return 0x5000;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ptp_send_raw(PtpSock *s, uint8_t type, uint32_t seq, uint32_t ack, const uint8_t *data, int len) {
    uint8_t b[12 + PTP_MSS];
    if (len > PTP_MSS) len = PTP_MSS;
    b[0] = type;
    b[1] = b[2] = b[3] = 0;
    put32(b + 4, seq);
    put32(b + 8, ack);
    if (len > 0 && data) memcpy(b + 12, data, (size_t)len);
    chan_send(s->pmac, CH_PTP, s->lport, s->pport, b, 12 + len);
}
static void ptp_send_ack(PtpSock *s) {
    ptp_send_raw(s, PTPT_ACK, s->sseq, s->rack, NULL, 0);
    s->need_ack = 0;
}
// send every unacked byte (chunks of PTP_MSS); also exercises the retransmit timer
static void ptp_send_unacked(PtpSock *s) {
    uint32_t base = s->sseq - (uint32_t)s->sck;
    for (int off = 0; off < s->sck; off += PTP_MSS) {
        int n = s->sck - off < PTP_MSS ? s->sck - off : PTP_MSS;
        ptp_send_raw(s, PTPT_DATA, base + (uint32_t)off, s->rack, s->sbuf + off, n);
    }
    s->need_ack = 0;
    s->last_tx_ms = now_ms();
}

static void ptp_free(PtpSock *s) {
    if (s->listener >= 0 && s->listener < PTP_MAX) {
        PtpSock *l = &g_ptp[s->listener];
        for (int i = 0; i < l->npending; i++)
            if (l->pending[i] == (int)(s - g_ptp)) {
                memmove(&l->pending[i], &l->pending[i + 1], sizeof l->pending[0] * (size_t)(l->npending - i - 1));
                l->npending--;
                break;
            }
    }
    free(s->sbuf);
    free(s->rbuf);
    memset(s, 0, sizeof *s);
    s->listener = -1;
}

static int ptp_alloc(uint8_t *pmac, uint16_t lport, uint16_t pport, int state) {
    for (int i = 0; i < PTP_MAX; i++) {
        PtpSock *s = &g_ptp[i];
        if (s->used) continue;
        memset(s, 0, sizeof *s);
        s->sbuf = (uint8_t *)malloc(PTP_SBUF);
        s->rbuf = (uint8_t *)malloc(PTP_RBUF);
        if (!s->sbuf || !s->rbuf) {
            free(s->sbuf);
            free(s->rbuf);
            memset(s, 0, sizeof *s);
            return -1;
        }
        s->used = 1;
        s->state = state;
        if (pmac) memcpy(s->pmac, pmac, 6);
        s->lport = lport;
        s->pport = pport;
        s->listener = -1;
        s->rexmit_ms = 150;
        return i;
    }
    return -1;
}

// a packet for one of our PTP sockets: [type][0,0,0][seq u32][ack u32][payload...]
static void ptp_on_packet(const uint8_t *src, uint16_t sport, uint16_t dport, const uint8_t *d, int len) {
    if (len < 12) return;
    uint8_t type = d[0];
    uint32_t seq = get32(d + 4), ack = get32(d + 8);
    const uint8_t *data = d + 12;
    int dlen = len - 12;
    uint64_t now = now_ms();
    if (dbg_on()) fprintf(stderr, "net:   PtpRX type=%d sport=%u dport=%u seq=%u ack=%u dlen=%d\n", type, sport, dport, seq, ack, dlen);

    if (type == PTPT_SYN) {
        // find the listening socket bound to dport
        for (int i = 0; i < PTP_MAX; i++) {
            PtpSock *l = &g_ptp[i];
            if (!l->used || l->state != PTP_LISTEN || l->lport != dport) continue;
            int ci = ptp_alloc(src, dport, sport, PTP_SYN_RCVD);
            if (ci < 0) return;
            PtpSock *ch = &g_ptp[ci];
            ch->listener = i;
            ch->rack = seq + 1;
            ch->sseq = (g_ptp_isn += 0x10001u);
            ch->last_tx_ms = now;
            ptp_send_raw(ch, PTPT_SYNACK, ch->sseq, ch->rack, NULL, 0);
            ch->sseq += 1;  // SYN consumes one sequence number
            return;
        }
        return;
    }

    // connected / connecting sockets
    PtpSock *s = NULL;
    for (int i = 0; i < PTP_MAX; i++) {
        PtpSock *t = &g_ptp[i];
        if (t->used && t->state != PTP_LISTEN && t->lport == dport && t->pport == sport && mac_eq(t->pmac, src)) {
            s = t;
            break;
        }
    }
    if (!s) return;

    if (type == PTPT_SYNACK) {
        if (s->state == PTP_SYN_SENT && ack == s->sseq) {
            s->state = PTP_ESTABLISHED;
            s->rack = seq + 1;
            ptp_send_ack(s);
        }
        return;
    }
    if (type == PTPT_FIN) {
        ptp_send_ack(s);
        // Keep the socket until the game reads whatever is still buffered or
        // closes it; dropping it here loses data that arrived just before FIN.
        s->state = PTP_CLOSED;
        s->sck = 0;
        if (s->listener >= 0 && s->listener < PTP_MAX) {
            PtpSock *l = &g_ptp[s->listener];
            for (int i = 0; i < l->npending; i++)
                if (l->pending[i] == (int)(s - g_ptp)) {
                    memmove(&l->pending[i], &l->pending[i + 1], sizeof l->pending[0] * (size_t)(l->npending - i - 1));
                    l->npending--;
                    break;
                }
        }
        return;
    }
    if (type == PTPT_ACK || type == PTPT_DATA) {
        // they acknowledge our bytes [base .. ack)
        uint32_t base = s->sseq - (uint32_t)s->sck;
        int32_t acked = (int32_t)(ack - base);
        if (s->state == PTP_SYN_RCVD) {
            if (ack == s->sseq) {  // handshake complete; queue for the listener
                s->state = PTP_ESTABLISHED;
                if (s->listener >= 0) {
                    PtpSock *l = &g_ptp[s->listener];
                    if (l->npending < 4) l->pending[l->npending++] = (int)(s - g_ptp);
                }
            }
        } else if (s->state == PTP_ESTABLISHED && acked > 0) {
            if (acked > s->sck) acked = s->sck;
            memmove(s->sbuf, s->sbuf + acked, (size_t)(s->sck - acked));
            s->sck -= acked;
        }
    }
    if (type == PTPT_DATA && s->state == PTP_ESTABLISHED) {
        if (dlen > 0) {
            if (seq == s->rack) {
                int space = PTP_RBUF - s->rlen;
                if (dlen <= space) {
                    memcpy(s->rbuf + s->rlen, data, (size_t)dlen);
                    s->rlen += dlen;
                    s->rack += (uint32_t)dlen;
                }
            }
            s->need_ack = 1;  // ack new data, duplicates and gaps (peer retransmits)
        }
    }
}

static void ptp_tick(uint64_t now) {
    for (int i = 0; i < PTP_MAX; i++) {
        PtpSock *s = &g_ptp[i];
        if (!s->used) continue;
        if (s->state == PTP_SYN_SENT) {
            if (now - s->last_tx_ms >= 250 && s->tries < 40) {
                s->tries++;
                ptp_send_raw(s, PTPT_SYN, s->sseq - 1, 0, NULL, 0);
                s->last_tx_ms = now;
            }
        } else if (s->state == PTP_SYN_RCVD) {
            if (now - s->last_tx_ms >= 250) {
                if (s->tries < 40) {
                    s->tries++;
                    ptp_send_raw(s, PTPT_SYNACK, s->sseq - 1, s->rack, NULL, 0);
                    s->last_tx_ms = now;
                } else {
                    ptp_free(s);  // handshake never completed
                }
            }
        } else if (s->state == PTP_ESTABLISHED) {
            if (s->need_ack) ptp_send_ack(s);
            if (s->sck > 0 && now - s->last_tx_ms >= s->rexmit_ms) ptp_send_unacked(s);
        }
    }
}

void sceNetAdhocPtpOpen(Ctx *c) {
    netlog("sceNetAdhocPtpOpen", c);
    const uint8_t *dstmac = ARG(2) ? (const uint8_t *)host(ARG(2)) : NULL;
    uint32_t sport = ARG(1) & 0xFFFF, dport = ARG(3) & 0xFFFF;
    uint32_t flag = SARG(3);
    fprintf(stderr, "net:   PtpOpen srcport=%u dstport=%u bufsize=%u rexmt=%u cnt=%u flag=%u\n", sport, dport, SARG(0),
            SARG(1), SARG(2), flag);
    if (!dstmac || dport == 0 || dport == 0xFFFF) {
        RET(ADHOC_ERR_INVALID_PORT);
        return;
    }
    uint16_t lport = sport ? (uint16_t)sport : ptp_ephemeral_port();
    int idx = ptp_alloc(dstmac, lport, (uint16_t)dport, PTP_SYN_SENT);
    if (idx < 0) {
        RET(ADHOC_ERR_PORT_IN_USE);
        return;
    }
    PtpSock *s = &g_ptp[idx];
    s->sseq = (g_ptp_isn += 0x10001u);
    s->last_tx_ms = now_ms();
    ptp_send_raw(s, PTPT_SYN, s->sseq, 0, NULL, 0);
    s->sseq += 1;  // SYN consumes one sequence number
    // Open blocks until the handshake completes (up to ~4 s)
    uint64_t deadline = hle_time_us() + 4000000ull;
    while (s->state == PTP_SYN_SENT && hle_time_us() < deadline) thread_delay(c, 1000, 0);
    if (s->state != PTP_ESTABLISHED) {
        fprintf(stderr, "net:   PtpOpen -> timeout (state %d)\n", s->state);
        ptp_free(s);
        RET(ADHOC_ERR_TIMEOUT);
        return;
    }
    if (dbg_on()) fprintf(stderr, "net:   PtpOpen -> id=%d lport=%u pport=%u\n", idx + 1, s->lport, s->pport);
    RET((uint32_t)(idx + 1));
}
void sceNetAdhocPtpListen(Ctx *c) {
    netlog("sceNetAdhocPtpListen", c);
    uint32_t sport = ARG(1) & 0xFFFF, backlog = SARG(1);
    fprintf(stderr, "net:   PtpListen port=%u bufsize=%u rexmt=%u cnt=%u backlog=%u flag=%u\n", sport, ARG(2), ARG(3),
            SARG(0), backlog, SARG(2));
    if (sport == 0 || sport == 0xFFFF) {
        RET(ADHOC_ERR_INVALID_PORT);
        return;
    }
    for (int i = 0; i < PTP_MAX; i++)
        if (g_ptp[i].used && g_ptp[i].state == PTP_LISTEN && g_ptp[i].lport == (uint16_t)sport) {
            RET(ADHOC_ERR_PORT_IN_USE);
            return;
        }
    int idx = ptp_alloc(NULL, (uint16_t)sport, 0, PTP_LISTEN);
    if (idx < 0) {
        RET(ADHOC_ERR_PORT_IN_USE);
        return;
    }
    g_ptp[idx].backlog = backlog > 4 ? 4 : (int)backlog;
    RET((uint32_t)(idx + 1));
}
void sceNetAdhocPtpAccept(Ctx *c) {
    netlog("sceNetAdhocPtpAccept", c);
    int id = (int)ARG(0);
    uint32_t macout = ARG(1), portout = ARG(2), timeout = ARG(3);
    int flag = (int)SARG(0);
    PtpSock *s = ptp_get(id);
    if (!s || s->state != PTP_LISTEN) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    uint64_t deadline = timeout ? hle_time_us() + timeout : 0;
    for (;;) {
        if (s->npending > 0) {
            int ci = s->pending[0];
            memmove(&s->pending[0], &s->pending[1], sizeof s->pending[0] * (size_t)(s->npending - 1));
            s->npending--;
            PtpSock *ch = &g_ptp[ci];
            ch->listener = -1;
            if (macout) memcpy(host(macout), ch->pmac, 6);
            if (portout) mem_w16(portout, ch->pport);
            RET((uint32_t)(ci + 1));
            return;
        }
        if (flag & ADHOC_F_NONBLOCK) {
            RET(ADHOC_ERR_WOULD_BLOCK);
            return;
        }
        if (deadline && hle_time_us() >= deadline) {
            RET(ADHOC_ERR_TIMEOUT);
            return;
        }
        thread_delay(c, 1000, 0);
    }
}
void sceNetAdhocPtpConnect(Ctx *c) {
    netlog("sceNetAdhocPtpConnect", c);
    int id = (int)ARG(0);
    uint32_t timeout = ARG(1);
    int flag = (int)ARG(2);
    PtpSock *s = ptp_get(id);
    if (!s) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    if (s->state == PTP_ESTABLISHED) {
        RET(0);
        return;
    }
    if (s->state != PTP_SYN_SENT) {
        RET(ADHOC_ERR_NOT_CONNECTED);
        return;
    }
    uint64_t deadline = timeout ? hle_time_us() + timeout : 0;
    for (;;) {
        if (s->state == PTP_ESTABLISHED) {
            RET(0);
            return;
        }
        if (s->state != PTP_SYN_SENT) {
            RET(ADHOC_ERR_TIMEOUT);
            return;
        }
        if (flag & ADHOC_F_NONBLOCK) {
            RET(ADHOC_ERR_WOULD_BLOCK);
            return;
        }
        if (deadline && hle_time_us() >= deadline) {
            RET(ADHOC_ERR_TIMEOUT);
            return;
        }
        thread_delay(c, 1000, 0);
    }
}
void sceNetAdhocPtpSend(Ctx *c) {
    static uint64_t last_log;
    if (now_ms() >= last_log + 2000) {
        last_log = now_ms();
        netlog("sceNetAdhocPtpSend", c);
    }
    int id = (int)ARG(0);
    uint32_t data = ARG(1), lenptr = ARG(2), timeout = ARG(3);
    int flag = (int)SARG(0);
    PtpSock *s = ptp_get(id);
    if (!s || s->state == PTP_LISTEN) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    if (s->state != PTP_ESTABLISHED) {
        RET(ADHOC_ERR_NOT_CONNECTED);
        return;
    }
    int want = lenptr ? (int)mem_r32(lenptr) : 0;
    if (dbg_on()) {
        fprintf(stderr, "net:   PtpSend id=%d want=%d flag=%d data=", id, want, flag);
        for (int i = 0; data && i < want && i < 48; i++) fprintf(stderr, "%02X", mem_r8(data + (uint32_t)i));
        fprintf(stderr, "\n");
    }
    if (want < 0 || (want > 0 && !data)) {
        RET(ADHOC_ERR_INVALID_DATALEN);
        return;
    }
    if (want == 0) {
        RET(0);
        return;
    }
    int done = 0;
    uint64_t deadline = timeout ? hle_time_us() + timeout : 0;
    for (;;) {
        int space = PTP_SBUF - s->sck;
        int n = want - done < space ? want - done : space;
        if (n > 0) {
            memcpy(s->sbuf + s->sck, host(data + (uint32_t)done), (size_t)n);
            s->sck += n;
            s->sseq += (uint32_t)n;  // new bytes get the next sequence numbers
            done += n;
            ptp_send_unacked(s);
        }
        if (done == want) break;
        if (s->state != PTP_ESTABLISHED) break;
        if (flag & ADHOC_F_NONBLOCK) break;
        if (deadline && hle_time_us() >= deadline) break;
        thread_delay(c, 1000, 0);
    }
    if (lenptr) mem_w32(lenptr, (uint32_t)done);
    if (dbg_on()) fprintf(stderr, "net:   PtpSend id=%d done=%d/%d ret=%d\n", id, done, want, done > 0 ? 0 : (int)ADHOC_ERR_WOULD_BLOCK);
    RET(done > 0 ? 0 : ADHOC_ERR_WOULD_BLOCK);
}
void sceNetAdhocPtpRecv(Ctx *c) {
    static uint64_t last_log;
    if (now_ms() >= last_log + 2000) {
        last_log = now_ms();
        netlog("sceNetAdhocPtpRecv", c);
    }
    int id = (int)ARG(0);
    uint32_t data = ARG(1), lenptr = ARG(2), timeout = ARG(3);
    int flag = (int)SARG(0);
    PtpSock *s = ptp_get(id);
    if (!s || s->state == PTP_LISTEN) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    if (s->state != PTP_ESTABLISHED && s->state != PTP_CLOSED) {
        RET(ADHOC_ERR_NOT_CONNECTED);
        return;
    }
    uint64_t deadline = timeout ? hle_time_us() + timeout : 0;
    for (;;) {
        if (s->rlen > 0) {
            int want = lenptr ? (int)mem_r32(lenptr) : 0;
            int n = want < s->rlen ? want : s->rlen;
            if (n > 0 && data) memcpy(host(data), s->rbuf, (size_t)n);
            memmove(s->rbuf, s->rbuf + n, (size_t)(s->rlen - n));
            s->rlen -= n;
            if (lenptr) mem_w32(lenptr, (uint32_t)n);
            if (dbg_on()) {
                fprintf(stderr, "net:   PtpRecv id=%d n=%d data=", id, n);
                for (int i = 0; i < n && i < 48; i++) fprintf(stderr, "%02X", mem_r8(data + (uint32_t)i));
                fprintf(stderr, "\n");
            }
            RET(0);
            return;
        }
        if (flag & ADHOC_F_NONBLOCK) {
            static uint64_t last_wb;
            if (dbg_on() && now_ms() >= last_wb + 500) {
                last_wb = now_ms();
                fprintf(stderr, "net:   PtpRecv id=%d would block (state=%d)\n", id, s->state);
            }
            RET(ADHOC_ERR_WOULD_BLOCK);
            return;
        }
        if (s->state != PTP_ESTABLISHED) {
            RET(ADHOC_ERR_NOT_CONNECTED);
            return;
        }
        if (deadline && hle_time_us() >= deadline) {
            RET(ADHOC_ERR_TIMEOUT);
            return;
        }
        thread_delay(c, 1000, 0);
    }
}
void sceNetAdhocPtpFlush(Ctx *c) {
    netlog("sceNetAdhocPtpFlush", c);
    int id = (int)ARG(0);
    uint32_t timeout = ARG(1);
    int flag = (int)ARG(2);
    PtpSock *s = ptp_get(id);
    if (!s || s->state == PTP_LISTEN) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    if (s->state != PTP_ESTABLISHED) {
        RET(0);
        return;
    }
    uint64_t deadline = timeout ? hle_time_us() + timeout : 0;
    for (;;) {
        if (s->sck == 0) {
            RET(0);
            return;
        }
        if (flag & ADHOC_F_NONBLOCK) {
            RET(ADHOC_ERR_WOULD_BLOCK);
            return;
        }
        if (deadline && hle_time_us() >= deadline) {
            RET(ADHOC_ERR_TIMEOUT);
            return;
        }
        thread_delay(c, 1000, 0);
    }
}
void sceNetAdhocPtpClose(Ctx *c) {
    netlog("sceNetAdhocPtpClose", c);
    int id = (int)ARG(0);
    PtpSock *s = ptp_get(id);
    if (!s) {
        RET(ADHOC_ERR_INVALID_SOCKET_ID);
        return;
    }
    if (s->state == PTP_ESTABLISHED || s->state == PTP_SYN_RCVD || s->state == PTP_SYN_SENT)
        ptp_send_raw(s, PTPT_FIN, s->sseq, s->rack, NULL, 0);
    ptp_free(s);
    RET(0);
}


// ---------------------------------------------------------------- sceNetAdhocctl

void sceNetAdhocctlInit(Ctx *c) {
    netlog("sceNetAdhocctlInit", c);
    g_ctl_state = CTL_DISCONNECTED;
    g_group_active = 0;
    g_ctl_handler = 0;
    memset(g_peers, 0, sizeof g_peers);
    RET(0);
}
void sceNetAdhocctlTerm(Ctx *c) { netlog("sceNetAdhocctlTerm", c); g_group_active = 0; RET(0); }
void sceNetAdhocctlGetState(Ctx *c) {
    static uint64_t last_log;
    if (now_ms() >= last_log + 2000) {
        last_log = now_ms();
        netlog("sceNetAdhocctlGetState", c);
    }
    if (ARG(0)) mem_w32(ARG(0), (uint32_t)g_ctl_state);
    RET(0);
}
void sceNetAdhocctlAddHandler(Ctx *c) {
    netlog("sceNetAdhocctlAddHandler", c);
    g_ctl_handler = ARG(0);
    g_ctl_arg = ARG(1);
    RET(0);  // 0 = success
}
void sceNetAdhocctlDelHandler(Ctx *c) {
    netlog("sceNetAdhocctlDelHandler", c);
    g_ctl_handler = 0;
    RET(0);
}
void sceNetAdhocctlConnect(Ctx *c) {
    const char *name = ARG(0) ? (const char *)host(ARG(0)) : "";
    fprintf(stderr, "net: sceNetAdhocctlConnect(group \"%s\") ra=%08X\n", name, c->r[31]);
    net_open();
    memset(g_group, 0, sizeof g_group);
    strncpy((char *)g_group, name, 7);
    memset(g_peers, 0, sizeof g_peers);
    g_ctl_state = CTL_CONNECTING;
    g_group_active = 1;
    g_next_register_ms = 0;  // register on the next scheduler pass
    g_connect_deadline_ms = now_ms() + 5000;
    RET(0);
}
void sceNetAdhocctlDisconnect(Ctx *c) {
    netlog("sceNetAdhocctlDisconnect", c);
    if (g_group_active && g_ctl_state == CTL_CONNECTED) {
        g_ctl_state = CTL_DISCONNECTED;
        g_group_active = 0;
        ctl_event(2);  // disconnected
    }
    RET(0);
}
// sceNetAdhocctlGetPeerInfo(mac, size, SceNetAdhocctlPeerInfo *info)
// struct: next(4), nickname[128], mac[6], padding[6], timestamp(4)
void sceNetAdhocctlGetPeerInfo(Ctx *c) {
    static uint64_t last_log;
    if (now_ms() >= last_log + 2000) { last_log = now_ms(); netlog("sceNetAdhocctlGetPeerInfo", c); }
    const uint8_t *mac = ARG(0) ? (const uint8_t *)host(ARG(0)) : NULL;
    uint32_t size = ARG(1), out = ARG(2);
    CtlPeer *p = mac ? peer_find(mac) : NULL;
    if (!p || !out || size < 148) {
        if (dbg_on()) {
            static uint64_t last_nf;
            if (now_ms() >= last_nf + 1000) {
                last_nf = now_ms();
                fprintf(stderr, "net: GetPeerInfo miss mac=%02X:%02X:%02X:%02X:%02X:%02X out=%08X size=%u; have",
                        mac ? mac[0] : 0, mac ? mac[1] : 0, mac ? mac[2] : 0, mac ? mac[3] : 0, mac ? mac[4] : 0,
                        mac ? mac[5] : 0, out, size);
                for (int i = 0; i < 16; i++)
                    if (g_peers[i].used)
                        fprintf(stderr, " %02X:%02X:%02X:%02X:%02X:%02X", g_peers[i].mac[0], g_peers[i].mac[1],
                                g_peers[i].mac[2], g_peers[i].mac[3], g_peers[i].mac[4], g_peers[i].mac[5]);
                fprintf(stderr, " my=%02X:%02X:%02X:%02X:%02X:%02X\n", g_my_mac[0], g_my_mac[1], g_my_mac[2],
                        g_my_mac[3], g_my_mac[4], g_my_mac[5]);
            }
        }
        RET(0x80410715u);  // not found
        return;
    }
    memset(host(out), 0, size);
    mem_w32(out, 0);
    memcpy(host(out + 4), p->nick, strlen(p->nick) + 1);
    memcpy(host(out + 132), p->mac, 6);
    // This is the 152-byte SceNetAdhocctlPeerInfo layout the game polls every frame:
    // padding u16 at 138, flags u32 at 140, then a 64-bit receive timestamp at 144.
    // The game treats an unchanged timestamp as "peer silent for 180 frames" and
    // deletes the lobby entry, so it must move forward like the PSP's clock.
    mem_w32(out + 140, 0x0400);
    uint64_t t = hle_time_us();
    mem_w32(out + 144, (uint32_t)t);
    mem_w32(out + 148, (uint32_t)(t >> 32));
    RET(0);
}

// ---------------------------------------------------------------- sceNetAdhocMatching

void sceNetAdhocMatchingInit(Ctx *c) { netlog("sceNetAdhocMatchingInit", c); RET(0); }
void sceNetAdhocMatchingTerm(Ctx *c) {
    netlog("sceNetAdhocMatchingTerm", c);
    memset(g_match, 0, sizeof g_match);
    g_next_match_id = 1;
    // The game tears the matching session down when the lobby handshake has
    // succeeded, then waits for adhocctl to report DISCONNECTED before it
    // reconnects to the match's own group. Follow the PSP flow and leave the
    // lobby group once the matching context is gone.
    if (g_ctl_state == CTL_CONNECTED) {
        g_ctl_state = CTL_DISCONNECTED;
        g_group_active = 0;
        ctl_event(2);
    }
    RET(0);
}
void sceNetAdhocMatchingCreate(Ctx *c) {
    netlog("sceNetAdhocMatchingCreate", c);
    for (int i = 0; i < 2; i++)
        if (!g_match[i].used) {
            Matching *m = &g_match[i];
            memset(m, 0, sizeof *m);
            m->used = 1;
            m->id = g_next_match_id++;
            m->mode = (int)ARG(0);
            m->max_peers = (int)ARG(1);
            m->port = (int)(ARG(2) & 0xFFFF);
            m->buf_size = (int)ARG(3);
            m->hello_delay = (int)ARG(4);
            m->hello_retry = (int)ARG(5);
            m->ping_delay = (int)ARG(6);
            m->ping_timeout = (int)ARG(7);
            m->callback = mem_r32(c->r[29] + 0);  // 9th argument on the guest stack
            fprintf(stderr, "net: matching create id=%d mode=%d max=%d port=%d buf=%d helloDelay=%d retry=%d ping=%d/%d cb=%08X\n",
                    m->id, m->mode, m->max_peers, m->port, m->buf_size, m->hello_delay, m->hello_retry,
                    m->ping_delay, m->ping_timeout, m->callback);
            RET((uint32_t)m->id);
            return;
        }
    RET(0x80410714u);  // no memory
}
void sceNetAdhocMatchingDelete(Ctx *c) {
    netlog("sceNetAdhocMatchingDelete", c);
    Matching *m = match_by_id((int)ARG(0));
    if (m) memset(m, 0, sizeof *m);
    RET(0);
}
void sceNetAdhocMatchingStart(Ctx *c) {
    netlog("sceNetAdhocMatchingStart", c);
    Matching *m = match_by_id((int)ARG(0));
    if (!m) { RET(0x80410704u); return; }
    m->started = 1;
    m->next_hello_ms = 0;
    RET(0);
}
void sceNetAdhocMatchingStop(Ctx *c) {
    netlog("sceNetAdhocMatchingStop", c);
    Matching *m = match_by_id((int)ARG(0));
    if (m) m->started = 0;
    RET(0);
}
void sceNetAdhocMatchingSetHelloOpt(Ctx *c) {
    netlog("sceNetAdhocMatchingSetHelloOpt", c);
    Matching *m = match_by_id((int)ARG(0));
    int len = (int)ARG(1);
    if (m && ARG(2) && len > 0) {
        if (len > (int)sizeof m->hello) len = (int)sizeof m->hello;
        memcpy(m->hello, host(ARG(2)), (size_t)len);
        m->hello_len = len;
    }
    RET(0);
}
void sceNetAdhocMatchingSelectTarget(Ctx *c) {
    netlog("sceNetAdhocMatchingSelectTarget", c);
    Matching *m = match_by_id((int)ARG(0));
    const uint8_t *mac = ARG(1) ? (const uint8_t *)host(ARG(1)) : NULL;
    int optlen = (int)ARG(2);
    const uint8_t *opt = ARG(3) ? (const uint8_t *)host(ARG(3)) : NULL;
    if (!m || !mac) { RET(0x80410704u); return; }
    if (optlen >= 4 && opt) {
        fprintf(stderr, "net: SelectTarget %02X:%02X:%02X:%02X:%02X:%02X optlen %d opt=", mac[0], mac[1], mac[2], mac[3],
                mac[4], mac[5], optlen);
        for (int i = 0; i < optlen && i < 16; i++) fprintf(stderr, "%02X", opt[i]);
        fprintf(stderr, "\n");
    }
    if (dbg_on()) dbg_lobby("SelectTarget");
    MPeer *p = match_peer(m, mac, 1);
    if (!p) { RET(0x80410714u); return; }
    if (p->got_request && !p->established) {
        // they asked us first: this is the acceptance -> send ACCEPT, local EVENT_ESTABLISHED(7)
        p->got_request = 0;
        p->established = 1;
        match_send(m, mac, MP_ACCEPT, opt, optlen);
        match_event(m, 7, mac, NULL, 0);
    } else if (!p->we_requested && !p->established) {
        p->we_requested = 1;
        match_send(m, mac, MP_REQUEST, opt, optlen);
    }
    RET(0);
}
void sceNetAdhocMatchingCancelTarget(Ctx *c) {
    netlog("sceNetAdhocMatchingCancelTarget", c);
    Matching *m = match_by_id((int)ARG(0));
    const uint8_t *mac = ARG(1) ? (const uint8_t *)host(ARG(1)) : NULL;
    if (!m || !mac) { RET(0x80410704u); return; }
    MPeer *p = match_peer(m, mac, 0);
    if (p) { p->got_request = 0; p->we_requested = 0; }
    match_send(m, mac, MP_CANCEL, NULL, 0);
    RET(0);
}
