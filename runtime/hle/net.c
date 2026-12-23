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

static void match_event(Matching *m, int event, const uint8_t *mac, const uint8_t *opt, int optlen) {
    if (!m->callback) return;
    if (optlen > CB_SLOT_SIZE - 8) optlen = CB_SLOT_SIZE - 8;
    uint32_t macptr = 0;
    uint32_t optptr = cb_alloc(mac, opt, optlen, &macptr);
    fprintf(stderr, "net: matching %d event %d mac %02X:%02X:%02X:%02X:%02X:%02X optlen %d\n", m->id, event,
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], optlen);
    hle_queue_callback_sched(m->callback, (uint32_t)m->id, (uint32_t)event, macptr, (uint32_t)optlen, optptr);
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
        match_event(m, 2, src, opt, optlen);
        break;
    case MP_ACCEPT:   // they accepted our request -> EVENT_ACCEPT(6), then EVENT_ESTABLISHED(7)
        if (p) {
            p->we_requested = 0;
            p->established = 1;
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
        case CH_PDP: break;  // TODO PDP
        case CH_PTP: break;  // TODO PTP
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
            m->next_hello_ms = now + 300;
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

// ---------------------------------------------------------------- sceNetAdhoc (PDP/PTP): not yet

void sceNetAdhocInit(Ctx *c) { netlog("sceNetAdhocInit", c); RET(0); }
void sceNetAdhocTerm(Ctx *c) { netlog("sceNetAdhocTerm", c); RET(0); }
void sceNetAdhocPdpCreate(Ctx *c) { netlog("sceNetAdhocPdpCreate", c); RET(0x80020101u); }
void sceNetAdhocPdpDelete(Ctx *c) { netlog("sceNetAdhocPdpDelete", c); RET(0x80020101u); }
void sceNetAdhocPdpSend(Ctx *c) { netlog("sceNetAdhocPdpSend", c); RET(0x80020101u); }
void sceNetAdhocPdpRecv(Ctx *c) { netlog("sceNetAdhocPdpRecv", c); RET(0x80020101u); }
void sceNetAdhocPtpOpen(Ctx *c) { netlog("sceNetAdhocPtpOpen", c); RET(0x80020101u); }
void sceNetAdhocPtpClose(Ctx *c) { netlog("sceNetAdhocPtpClose", c); RET(0x80020101u); }
void sceNetAdhocPtpListen(Ctx *c) { netlog("sceNetAdhocPtpListen", c); RET(0x80020101u); }
void sceNetAdhocPtpAccept(Ctx *c) { netlog("sceNetAdhocPtpAccept", c); RET(0x80020101u); }
void sceNetAdhocPtpConnect(Ctx *c) { netlog("sceNetAdhocPtpConnect", c); RET(0x80020101u); }
void sceNetAdhocPtpSend(Ctx *c) { netlog("sceNetAdhocPtpSend", c); RET(0x80020101u); }
void sceNetAdhocPtpRecv(Ctx *c) { netlog("sceNetAdhocPtpRecv", c); RET(0x80020101u); }
void sceNetAdhocPtpFlush(Ctx *c) { netlog("sceNetAdhocPtpFlush", c); RET(0x80020101u); }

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
    netlog("sceNetAdhocctlGetState", c);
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
        RET(0x80410715u);  // not found
        return;
    }
    memset(host(out), 0, size);
    mem_w32(out, 0);
    memcpy(host(out + 4), p->nick, strlen(p->nick) + 1);
    memcpy(host(out + 132), p->mac, 6);
    mem_w32(out + 144, p->timestamp);
    RET(0);
}

// ---------------------------------------------------------------- sceNetAdhocMatching

void sceNetAdhocMatchingInit(Ctx *c) { netlog("sceNetAdhocMatchingInit", c); RET(0); }
void sceNetAdhocMatchingTerm(Ctx *c) {
    netlog("sceNetAdhocMatchingTerm", c);
    memset(g_match, 0, sizeof g_match);
    g_next_match_id = 1;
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
    if (optlen >= 4 && opt) fprintf(stderr, "net: SelectTarget %02X:%02X:%02X:%02X:%02X:%02X optlen %d opt[0]=%d byte4=%d\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], optlen, (int)(opt[0] | (opt[1] << 8) | (opt[2] << 16) | (opt[3] << 24)), optlen > 4 ? opt[4] : -1);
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
