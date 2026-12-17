/*
 * =============================================================================
 * JARVIS AI OS — Network stack (kernel/net.c)
 * Language: C17
 *
 * IPv4 networking over Ethernet:
 *
 *   ARP     address resolution, with a cache; answers requests for our IP
 *   IPv4    send / receive (no fragmentation)
 *   ICMP    answers echo requests; ping
 *   UDP     send / receive on bound ports
 *   DHCP    obtains address, netmask, gateway and DNS server; renews
 *   DNS     resolves host names (A records)
 *   TCP     client connections: handshake, in-order receive, acknowledged
 *           send with retransmission, orderly close
 *   HTTP    plain http:// GET
 *
 * A dedicated kernel process ("net") polls the network card and runs the
 * protocol timers. Other processes call the functions at the bottom of this
 * file; those block (sleeping, not spinning) until the answer arrives or a
 * timeout expires. One mutex protects all state.
 *
 * Not implemented: TLS (so no https://), IPv6, listening TCP sockets, IP
 * fragmentation, TCP congestion control (sends are stop-and-wait).
 * =============================================================================
 */

#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define ETH_ARP   0x0806
#define ETH_IP    0x0800
#define IP_ICMP   1
#define IP_TCP    6
#define IP_UDP    17

#define TICKS_PER_SEC 100

static uint8_t  g_mac[6];
static uint32_t g_ip = 0, g_mask = 0, g_gw = 0, g_dns = 0;   /* host byte order */
static int      g_lock = -1;
static uint8_t  g_frame[1600];              /* outgoing frame (under the lock) */
static void   (*g_pkt_hook)(const uint8_t *, size_t) = NULL;

/* Firewall (Control Panel > Firewall): the section at the end of this file. */
static int fw_allows(uint32_t ip, uint16_t port, int proto);
static int fw_ping_blocked(void);

static const uint8_t MAC_BROADCAST[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

/* ---- Helpers ------------------------------------------------------------- */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static uint32_t sum16(const uint8_t *data, size_t len, uint32_t sum)
{
    for (size_t i = 0; i + 1 < len; i += 2) sum += (uint32_t)((data[i] << 8) | data[i + 1]);
    if (len & 1) sum += (uint32_t)(data[len - 1] << 8);
    return sum;
}

static uint16_t fold(uint32_t sum)
{
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static void net_lock(void)   { kmutex_lock(g_lock); }
static void net_unlock(void) { kmutex_unlock(g_lock); }

/* Sleep one tick with the lock released, so the net process can run. */
static void net_wait_tick(void)
{
    net_unlock();
    kthread_sleep(1);
    net_lock();
}

void nic_set_packet_hook(void (*hook)(const uint8_t *, size_t))
{
    g_pkt_hook = hook;
}

void net_format_ip(uint32_t ip, char *out, size_t n)
{
    snprintf(out, n, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

/* "a.b.c.d" -> address; returns 0 if the text is not a dotted quad. */
static int parse_ip(const char *s, uint32_t *out)
{
    uint32_t ip = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') return 0;
        uint32_t v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (uint32_t)(*s++ - '0'); if (v > 255) return 0; }
        ip = (ip << 8) | v;
        if (part < 3) { if (*s != '.') return 0; s++; }
    }
    if (*s) return 0;
    *out = ip;
    return 1;
}

/* ==========================================================================
 * Ethernet + ARP
 * ========================================================================== */
#define ARP_CACHE 16
static struct { uint32_t ip; uint8_t mac[6]; int valid; } g_arp[ARP_CACHE];
static int g_arp_next = 0;

static int eth_send(const uint8_t *dst, uint16_t type, size_t payload_len)
{
    memcpy(g_frame, dst, 6);
    memcpy(g_frame + 6, g_mac, 6);
    wr16(g_frame + 12, type);
    return nic_send(g_frame, 14 + payload_len);
}

static void arp_learn(uint32_t ip, const uint8_t *mac)
{
    if (!ip) return;
    for (int i = 0; i < ARP_CACHE; i++) {
        if (g_arp[i].valid && g_arp[i].ip == ip) { memcpy(g_arp[i].mac, mac, 6); return; }
    }
    g_arp[g_arp_next].ip = ip;
    memcpy(g_arp[g_arp_next].mac, mac, 6);
    g_arp[g_arp_next].valid = 1;
    g_arp_next = (g_arp_next + 1) % ARP_CACHE;
}

static const uint8_t *arp_lookup(uint32_t ip)
{
    for (int i = 0; i < ARP_CACHE; i++)
        if (g_arp[i].valid && g_arp[i].ip == ip) return g_arp[i].mac;
    return NULL;
}

static void arp_send(uint16_t oper, const uint8_t *dst_mac, const uint8_t *tha, uint32_t tpa)
{
    uint8_t *a = g_frame + 14;
    wr16(a, 1); wr16(a + 2, ETH_IP); a[4] = 6; a[5] = 4; wr16(a + 6, oper);
    memcpy(a + 8, g_mac, 6);  wr32(a + 14, g_ip);
    memcpy(a + 18, tha, 6);   wr32(a + 24, tpa);
    eth_send(dst_mac, ETH_ARP, 28);
}

static void arp_input(const uint8_t *a, size_t len)
{
    if (len < 28 || rd16(a) != 1 || rd16(a + 2) != ETH_IP) return;
    uint32_t spa = rd32(a + 14), tpa = rd32(a + 24);
    arp_learn(spa, a + 8);
    if (rd16(a + 6) == 1 && g_ip && tpa == g_ip)        /* who has our address? */
        arp_send(2, a + 8, a + 8, spa);
}

/* The Ethernet address to send to in order to reach `dst`. May block (up to
 * about a second) while asking the network, unless can_block is 0. */
static const uint8_t *next_hop_mac(uint32_t dst, int can_block)
{
    static const uint8_t zero[6] = { 0 };

    if (dst == 0xFFFFFFFFu) return MAC_BROADCAST;
    uint32_t hop = (g_mask && (dst & g_mask) == (g_ip & g_mask)) ? dst : g_gw;
    if (!hop) return NULL;

    const uint8_t *mac = arp_lookup(hop);
    for (int attempt = 0; !mac && attempt < 3; attempt++) {
        arp_send(1, MAC_BROADCAST, zero, hop);
        if (!can_block) return NULL;
        for (int t = 0; t < 40 && !(mac = arp_lookup(hop)); t++)
            net_wait_tick();
    }
    return mac;
}

/* ==========================================================================
 * IPv4
 * ========================================================================== */
static uint16_t g_ip_id = 1;

/* The payload must already be at g_frame + 34. */
static int ip_send(uint32_t src, uint32_t dst, uint8_t proto, size_t len, const uint8_t *mac)
{
    uint8_t *ip = g_frame + 14;
    if (!mac || len > 1480) return -1;
    ip[0] = 0x45; ip[1] = 0;
    wr16(ip + 2, (uint16_t)(20 + len));
    wr16(ip + 4, g_ip_id++);
    wr16(ip + 6, 0x4000);                       /* don't fragment */
    ip[8] = 64; ip[9] = proto;
    wr16(ip + 10, 0);
    wr32(ip + 12, src);
    wr32(ip + 16, dst);
    wr16(ip + 10, fold(sum16(ip, 20, 0)));
    return eth_send(mac, ETH_IP, 20 + len);
}

/* ==========================================================================
 * ICMP
 * ========================================================================== */
static struct { uint16_t id, seq; int got; uint64_t sent_tick, reply_tick; } g_ping;

static void icmp_input(uint32_t src, const uint8_t *p, size_t len)
{
    if (len < 8) return;
    if (p[0] == 8 && g_ip) {                    /* echo request: answer it */
        if (fw_ping_blocked()) return;          /* the firewall says no */
        const uint8_t *mac = next_hop_mac(src, 0);
        if (!mac || len > 1400) return;
        uint8_t *out = g_frame + 34;
        memcpy(out, p, len);
        out[0] = 0;
        wr16(out + 2, 0);
        wr16(out + 2, fold(sum16(out, len, 0)));
        ip_send(g_ip, src, IP_ICMP, len, mac);
    } else if (p[0] == 0 && rd16(p + 4) == g_ping.id && rd16(p + 6) == g_ping.seq) {
        g_ping.got = 1;
        g_ping.reply_tick = g_kstate.uptime_ticks;
    }
}

/* ==========================================================================
 * UDP
 * ========================================================================== */
#define UDP_SOCKS 4
static struct {
    uint16_t port;                              /* 0 = free */
    uint8_t  data[1500];
    size_t   len;
    int      ready;
} g_udp[UDP_SOCKS];

static void dhcp_input(const uint8_t *p, size_t len);

static int udp_send(uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                    const uint8_t *data, size_t len, const uint8_t *mac)
{
    uint8_t *u = g_frame + 34;
    if (len > 1472) return -1;
    wr16(u, sport); wr16(u + 2, dport); wr16(u + 4, (uint16_t)(8 + len)); wr16(u + 6, 0);
    memcpy(u + 8, data, len);
    return ip_send(src, dst, IP_UDP, 8 + len, mac);
}

/* Datagram sockets of Linux programs (kernel/linux.c): each keeps a few
 * datagrams with their sender, since a DNS lookup sends two questions (A and
 * AAAA) and reads both answers. */
#define LUDP_SOCKS 16
#define LUDP_QUEUE 4
static struct {
    int      used;
    uint16_t port;
    struct { uint8_t data[1500]; uint16_t len, sport; uint32_t sip; } q[LUDP_QUEUE];
    int      head, count;
} g_ludp[LUDP_SOCKS];

static void udp_input(uint32_t src, const uint8_t *p, size_t len)
{
    if (len < 8) return;
    uint16_t dport = rd16(p + 2);
    size_t dlen = rd16(p + 4);
    if (dlen < 8 || dlen > len) return;
    dlen -= 8;

    if (dport == 68) { dhcp_input(p + 8, dlen); return; }
    for (int i = 0; i < LUDP_SOCKS; i++) {
        if (!g_ludp[i].used || g_ludp[i].port != dport || g_ludp[i].count >= LUDP_QUEUE || dlen > 1500) continue;
        int slot = (g_ludp[i].head + g_ludp[i].count) % LUDP_QUEUE;
        memcpy(g_ludp[i].q[slot].data, p + 8, dlen);
        g_ludp[i].q[slot].len = (uint16_t)dlen;
        g_ludp[i].q[slot].sip = src;
        g_ludp[i].q[slot].sport = rd16(p);
        g_ludp[i].count++;
        return;
    }
    for (int i = 0; i < UDP_SOCKS; i++) {
        if (g_udp[i].port == dport && !g_udp[i].ready && dlen <= sizeof(g_udp[i].data)) {
            memcpy(g_udp[i].data, p + 8, dlen);
            g_udp[i].len = dlen;
            g_udp[i].ready = 1;
        }
    }
}

/* ==========================================================================
 * DHCP client
 * ========================================================================== */
enum { DHCP_IDLE = 0, DHCP_SELECTING, DHCP_REQUESTING, DHCP_BOUND, DHCP_STATIC };
/* A fixed address set in Control Panel > Network Connections (no DHCP), and
 * a chosen DNS server (0 = the one DHCP gives). */
static int      g_static_on;
static uint32_t g_static_ip, g_static_mask, g_static_gw, g_dns_fixed, g_dhcp_dns;
void net_time_sync_start(void);
static int      g_dhcp_state = DHCP_IDLE;
static uint32_t g_dhcp_xid, g_dhcp_server, g_dhcp_offer;
static uint64_t g_dhcp_tick, g_dhcp_renew_at;

static void dhcp_send(uint8_t type)
{
    static uint8_t m[300];
    memset(m, 0, sizeof(m));
    m[0] = 1; m[1] = 1; m[2] = 6;               /* request, Ethernet, 6-byte address */
    wr32(m + 4, g_dhcp_xid);
    wr16(m + 10, 0x8000);                       /* reply by broadcast */
    memcpy(m + 28, g_mac, 6);
    wr32(m + 236, 0x63825363);                  /* magic cookie */

    uint8_t *o = m + 240;
    *o++ = 53; *o++ = 1; *o++ = type;
    if (type == 3) {                            /* REQUEST */
        *o++ = 50; *o++ = 4; wr32(o, g_dhcp_offer); o += 4;
        *o++ = 54; *o++ = 4; wr32(o, g_dhcp_server); o += 4;
    }
    *o++ = 55; *o++ = 3; *o++ = 1; *o++ = 3; *o++ = 6;      /* want mask, router, DNS */
    *o++ = 255;
    udp_send(0, 0xFFFFFFFFu, 68, 67, m, sizeof(m), MAC_BROADCAST);
    g_dhcp_tick = g_kstate.uptime_ticks;
}

static void dhcp_input(const uint8_t *p, size_t len)
{
    if (len < 241 || p[0] != 2 || rd32(p + 4) != g_dhcp_xid || rd32(p + 236) != 0x63825363)
        return;

    uint8_t type = 0;
    uint32_t mask = 0, router = 0, dns = 0, server = 0, lease = 0;
    for (size_t i = 240; i + 1 < len && p[i] != 255;) {
        if (p[i] == 0) { i++; continue; }
        uint8_t opt = p[i], n = p[i + 1];
        const uint8_t *v = p + i + 2;
        if (i + 2 + n > len) break;
        if (opt == 53 && n >= 1) type = v[0];
        else if (opt == 1 && n >= 4) mask = rd32(v);
        else if (opt == 3 && n >= 4) router = rd32(v);
        else if (opt == 6 && n >= 4) dns = rd32(v);
        else if (opt == 54 && n >= 4) server = rd32(v);
        else if (opt == 51 && n >= 4) lease = rd32(v);
        i += 2u + n;
    }

    if (type == 2 && g_dhcp_state == DHCP_SELECTING) {          /* OFFER */
        g_dhcp_offer = rd32(p + 16);
        g_dhcp_server = server;
        g_dhcp_state = DHCP_REQUESTING;
        dhcp_send(3);
    } else if (type == 5 && g_dhcp_state == DHCP_REQUESTING) {  /* ACK */
        char ip[16], gw[16], d[16];
        g_ip = rd32(p + 16);
        g_mask = mask ? mask : 0xFFFFFF00u;
        g_gw = router;
        g_dhcp_dns = dns ? dns : router;
        g_dns = g_dns_fixed ? g_dns_fixed : g_dhcp_dns;
        g_dhcp_state = DHCP_BOUND;
        if (!lease) lease = 3600;
        g_dhcp_renew_at = g_kstate.uptime_ticks + (uint64_t)lease * TICKS_PER_SEC / 2;
        net_format_ip(g_ip, ip, sizeof(ip));
        net_format_ip(g_gw, gw, sizeof(gw));
        net_format_ip(g_dns, d, sizeof(d));
        terminal_printf("[NET] DHCP: address %s, gateway %s, DNS %s, lease %u s\n", ip, gw, d, lease);
        net_time_sync_start();
    } else if (type == 6) {                                     /* NAK: start over */
        g_dhcp_state = DHCP_IDLE;
    }
}

/* Once online: how far the PC's clock is from UTC, from an internet time
 * server (the clock may hold local time, as Windows keeps it). Linux
 * programs get real UTC from it; Tor (inside Tor Browser) refuses to work
 * with a clock that is hours off. In its own process: DNS and NTP wait. */
static uint32_t g_time_sync_pid;
static int g_time_sync_result;                  /* 0 never, 1 running, 2 synced, -1 no answer */
static int64_t g_time_sync_at;                  /* sys_unix_time() of the last answer */
static void time_sync_worker(void)
{
    int64_t utc;
    if (ntp_utc(&utc) == 0) {
        int64_t ahead = sys_unix_time() - utc;
        if (ahead != sys_utc_offset()) sys_set_utc_offset((int32_t)ahead);
        g_time_sync_at = sys_unix_time();
        g_time_sync_result = 2;
        terminal_printf("[TIME] clock is %d s ahead of UTC (internet time)\n", (int)ahead);
    } else {
        g_time_sync_result = -1;
        terminal_printf("[TIME] no internet time server answered; keeping UTC%+d s\n", -(int)sys_utc_offset());
    }
    kthread_exit(0);
}

/* "Set the time automatically" (Control Panel > Date and Time): on unless
 * the owner turned it off and set the time by hand. */
int sys_time_auto(void)
{
    char v[8];
    return reg_get_text("HKLM\\System\\Kryzen OS\\Time", "SetAutomatically", v, sizeof(v)) != 0 || v[0] != '0';
}

void sys_set_time_auto(int on)
{
    reg_set_sz("HKLM\\System\\Kryzen OS\\Time", "SetAutomatically", on ? "1" : "0");
    reg_flush_checked();
    if (on) net_time_sync_now();
}

/* Measure the clock against internet time now (background). */
int net_time_sync_now(void)
{
    if (g_time_sync_pid && proc_exists(g_time_sync_pid)) return 0;
    g_time_sync_result = 1;
    g_time_sync_pid = proc_spawn("timesync", time_sync_worker, PRIO_USER, 0);
    if (!g_time_sync_pid) { g_time_sync_result = -1; return -1; }
    return 0;
}

int net_time_sync_status(int64_t *when)
{
    if (when) *when = g_time_sync_at;
    return g_time_sync_result;
}

void net_time_sync_start(void)
{
    if (!sys_time_auto()) return;               /* the owner sets the time by hand */
    net_time_sync_now();
}

static void net_static_apply_locked(void);

static void dhcp_timer(void)
{
    uint64_t now = g_kstate.uptime_ticks;
    if (!nic_link_up()) return;
    if (g_static_on) {                                          /* fixed address: no DHCP */
        if (g_dhcp_state != DHCP_STATIC) { net_static_apply_locked(); net_time_sync_start(); }
        return;
    }

    if (g_dhcp_state == DHCP_BOUND) {
        if (now >= g_dhcp_renew_at) g_dhcp_state = DHCP_IDLE;   /* renew (address kept meanwhile) */
        return;
    }
    if (g_dhcp_state == DHCP_IDLE || now - g_dhcp_tick > 3 * TICKS_PER_SEC) {
        g_dhcp_xid = 0x4A560000u ^ (uint32_t)now ^ ((uint32_t)g_mac[5] << 8);
        g_dhcp_state = DHCP_SELECTING;
        dhcp_send(1);                                           /* DISCOVER */
    }
}

/* ==========================================================================
 * TCP (client side)
 * ========================================================================== */
#define TCP_SOCKS   32                      /* at most 32: kernel/linux.c sock_slot() keys its refcounts by id & 31 */
#define TCP_RXBUF   32768
#define TCP_MSS     1400
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

enum { TCP_CLOSED = 0, TCP_SYN_SENT, TCP_ESTABLISHED, TCP_FIN_SENT };

typedef struct {
    int      used, state;
    uint32_t rip;
    uint16_t rport, lport;
    uint32_t snd_nxt, snd_una, rcv_nxt;
    uint8_t *rx;
    uint32_t rx_head, rx_len;
    int      peer_fin, reset;
    uint8_t  mac[6];
} tcp_sock_t;

static tcp_sock_t g_tcp[TCP_SOCKS];
static uint16_t g_next_port = 49152;

static void tcp_output(tcp_sock_t *s, uint8_t flags, uint32_t seq, const uint8_t *data, size_t len)
{
    uint8_t *t = g_frame + 34;
    size_t hlen = (flags & TCP_SYN) ? 24 : 20;

    wr16(t, s->lport); wr16(t + 2, s->rport);
    wr32(t + 4, seq);
    wr32(t + 8, (flags & TCP_ACK) ? s->rcv_nxt : 0);
    t[12] = (uint8_t)((hlen / 4) << 4);
    t[13] = flags;
    wr16(t + 14, (uint16_t)(TCP_RXBUF - 1 - s->rx_len));        /* receive window */
    wr16(t + 16, 0); wr16(t + 18, 0);
    if (flags & TCP_SYN) { t[20] = 2; t[21] = 4; wr16(t + 22, TCP_MSS); }
    if (len) memcpy(t + hlen, data, len);

    uint8_t pseudo[12];
    wr32(pseudo, g_ip); wr32(pseudo + 4, s->rip);
    pseudo[8] = 0; pseudo[9] = IP_TCP; wr16(pseudo + 10, (uint16_t)(hlen + len));
    wr16(t + 16, fold(sum16(t, hlen + len, sum16(pseudo, 12, 0))));

    ip_send(g_ip, s->rip, IP_TCP, hlen + len, s->mac);
}

static void tcp_input(uint32_t src, const uint8_t *t, size_t len)
{
    if (len < 20) return;
    uint16_t sport = rd16(t), dport = rd16(t + 2);
    uint32_t seq = rd32(t + 4), ack = rd32(t + 8);
    uint8_t flags = t[13];
    size_t hlen = (size_t)(t[12] >> 4) * 4;
    if (hlen < 20 || hlen > len) return;
    const uint8_t *data = t + hlen;
    size_t dlen = len - hlen;

    tcp_sock_t *s = NULL;
    for (int i = 0; i < TCP_SOCKS; i++)
        if (g_tcp[i].used && g_tcp[i].rip == src && g_tcp[i].rport == sport && g_tcp[i].lport == dport)
            s = &g_tcp[i];
    if (!s) return;

    if (flags & TCP_RST) { s->reset = 1; return; }

    if (s->state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) && ack == s->snd_nxt) {
            s->rcv_nxt = seq + 1;
            s->snd_una = ack;
            s->state = TCP_ESTABLISHED;
            tcp_output(s, TCP_ACK, s->snd_nxt, NULL, 0);
        }
        return;
    }

    if ((flags & TCP_ACK) && (int32_t)(ack - s->snd_una) > 0 && (int32_t)(s->snd_nxt - ack) >= 0)
        s->snd_una = ack;

    int need_ack = 0;
    if (dlen) {
        need_ack = 1;
        if (seq == s->rcv_nxt) {                    /* in order: take what fits */
            uint32_t space = TCP_RXBUF - s->rx_len;
            uint32_t take = dlen < space ? (uint32_t)dlen : space;
            for (uint32_t i = 0; i < take; i++)
                s->rx[(s->rx_head + s->rx_len + i) % TCP_RXBUF] = data[i];
            s->rx_len += take;
            s->rcv_nxt += take;
            if (take < dlen) flags &= (uint8_t)~TCP_FIN;    /* rest (and FIN) will be resent */
        } else {
            flags &= (uint8_t)~TCP_FIN;             /* out of order: ask again */
        }
    }
    if ((flags & TCP_FIN) && seq + (uint32_t)dlen == s->rcv_nxt) {
        s->rcv_nxt++;
        s->peer_fin = 1;
        need_ack = 1;
    }
    if (need_ack)
        tcp_output(s, TCP_ACK, s->snd_nxt, NULL, 0);
}

/* ==========================================================================
 * Receive path
 * ========================================================================== */
static void ip_input(const uint8_t *eth_src, const uint8_t *ip, size_t len)
{
    if (len < 20 || (ip[0] >> 4) != 4) return;
    size_t ihl = (size_t)(ip[0] & 15) * 4;
    size_t total = rd16(ip + 2);
    if (ihl < 20 || total < ihl || total > len) return;
    if (fold(sum16(ip, ihl, 0)) != 0) return;               /* bad header checksum */
    if (rd16(ip + 6) & 0x3FFF) return;                      /* fragment: not supported */

    uint32_t src = rd32(ip + 12), dst = rd32(ip + 16);
    if (dst != g_ip && dst != 0xFFFFFFFFu && g_ip) return;

    if (g_pkt_hook) g_pkt_hook(ip, total);                  /* security monitor */

    /* Remember how to reach the sender, so replies never have to wait. */
    if (g_mask && (src & g_mask) == (g_ip & g_mask)) arp_learn(src, eth_src);

    const uint8_t *p = ip + ihl;
    size_t plen = total - ihl;
    switch (ip[9]) {
    case IP_ICMP: icmp_input(src, p, plen); break;
    case IP_UDP:  udp_input(src, p, plen);  break;
    case IP_TCP:  tcp_input(src, p, plen);  break;
    default: break;
    }
}

/* Called by the network card driver for every received frame. */
void net_receive(const uint8_t *frame, size_t len)
{
    if (len < 14) return;
    uint16_t type = rd16(frame + 12);
    if (type == ETH_ARP)      arp_input(frame + 14, len - 14);
    else if (type == ETH_IP)  ip_input(frame + 6, frame + 14, len - 14);
}

/* ---- The network process ------------------------------------------------- */
static int g_offline = 0;               /* airplane mode */
static int g_adapter_off = 0;           /* disabled in Device Manager */

static void net_process(void)
{
    for (;;) {
        net_lock();
        if (!g_offline && !g_adapter_off) {
            nic_poll();
            dhcp_timer();
        }
        net_unlock();
        kthread_sleep(1);
    }
}

/* Airplane mode: drop the address and stop all traffic; off again asks
 * DHCP for a new address. */
void net_set_offline(int off)
{
    if (g_lock < 0) return;
    net_lock();
    g_offline = off ? 1 : 0;
    g_ip = 0;
    g_dhcp_state = DHCP_IDLE;
    for (int i = 0; i < ARP_CACHE; i++) g_arp[i].valid = 0;
    net_unlock();
}

int net_is_offline(void) { return g_offline || g_adapter_off; }

/* Device Manager: disable the network adapter (no traffic, no address). */
void net_set_adapter_enabled(int on)
{
    if (g_lock < 0) return;
    net_lock();
    g_adapter_off = on ? 0 : 1;
    g_ip = 0;
    g_dhcp_state = DHCP_IDLE;
    for (int i = 0; i < ARP_CACHE; i++) g_arp[i].valid = 0;
    net_unlock();
}
int net_adapter_enabled(void) { return !g_adapter_off; }

/* Ask DHCP for an address again (keeps the old one until answered). */
void net_renew(void)
{
    if (g_lock < 0 || g_offline || g_adapter_off) return;
    net_lock();
    g_dhcp_state = DHCP_IDLE;
    net_unlock();
}

void net_init(void)
{
    if (!nic_is_ready()) {
        terminal_puts("[NET] No network adapter: networking disabled\n");
        return;
    }
    nic_get_mac(g_mac);
    g_lock = kmutex_create("net");
    proc_spawn("net", net_process, PRIO_SYSTEM, 0);
    terminal_puts("[NET] Network stack started (ARP, IPv4, ICMP, UDP, DHCP, DNS, TCP)\n");
}

/* ==========================================================================
 * Public API (callable from any process; these block)
 * ========================================================================== */
void net_get_info(net_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->adapter = nic_is_ready();
    if (!out->adapter) return;
    out->link = nic_link_up();
    out->configured = g_dhcp_state == DHCP_BOUND || g_ip != 0;
    out->ip = g_ip; out->mask = g_mask; out->gateway = g_gw; out->dns = g_dns;
    memcpy(out->mac, g_mac, 6);
    nic_get_counters(&out->rx_frames, &out->tx_frames);
}

/* Echo request; returns the round-trip time in ms, or -1 on timeout. */
int net_ping(uint32_t ip, int timeout_ms)
{
    static uint16_t seq = 0;
    if (g_lock < 0 || !g_ip) return -1;

    net_lock();
    const uint8_t *mac = next_hop_mac(ip, 1);
    if (!mac) { net_unlock(); return -1; }

    uint8_t *p = g_frame + 34;
    memset(p, 0, 40);
    p[0] = 8;
    g_ping.id = 0x4A56; g_ping.seq = ++seq; g_ping.got = 0;
    wr16(p + 4, g_ping.id); wr16(p + 6, g_ping.seq);
    for (int i = 8; i < 40; i++) p[i] = (uint8_t)i;
    wr16(p + 2, fold(sum16(p, 40, 0)));
    g_ping.sent_tick = g_kstate.uptime_ticks;
    ip_send(g_ip, ip, IP_ICMP, 40, mac);

    uint64_t deadline = g_ping.sent_tick + (uint64_t)timeout_ms / 10;
    while (!g_ping.got && g_kstate.uptime_ticks < deadline)
        net_wait_tick();
    int ms = g_ping.got ? (int)(g_ping.reply_tick - g_ping.sent_tick) * 10 : -1;
    net_unlock();
    return ms;
}

/* Host name (or dotted address) -> IPv4 address. 0 on success. */
int dns_resolve(const char *hostname, uint32_t *out_ip)
{
    static uint16_t qid = 0x1000;
    uint8_t q[300];

    if (parse_ip(hostname, out_ip)) return 0;
    /* "localhost" is this PC: a server the Linux layer runs (Ollama on
     * localhost:11434, Tor's SOCKS port). It must not depend on DNS, which
     * is not there when the PC is offline -- the very case it matters. */
    if (!strcmp(hostname, "localhost")) { *out_ip = (127u << 24) | 1u; return 0; }
    if (g_lock < 0 || !g_ip || !g_dns || strlen(hostname) > 250) return -1;

    net_lock();
    int sock = -1;
    for (int i = 0; i < UDP_SOCKS; i++) if (!g_udp[i].port) { sock = i; break; }
    const uint8_t *mac = sock >= 0 ? next_hop_mac(g_dns, 1) : NULL;
    if (!mac) { net_unlock(); return -1; }

    uint16_t port = (uint16_t)(53000 + (g_kstate.uptime_ticks & 0xFFF));
    g_udp[sock].port = port;
    int rc = -1;

    for (int attempt = 0; attempt < 3 && rc != 0; attempt++) {
        uint16_t id = ++qid;
        size_t n = 12;
        memset(q, 0, sizeof(q));
        wr16(q, id); wr16(q + 2, 0x0100); wr16(q + 4, 1);       /* recursion desired, 1 question */
        for (const char *p = hostname; *p;) {
            const char *dot = strchr(p, '.');
            size_t l = dot ? (size_t)(dot - p) : strlen(p);
            if (l == 0 || l > 63) { n = 0; break; }
            q[n++] = (uint8_t)l;
            memcpy(q + n, p, l); n += l;
            p = dot ? dot + 1 : p + l;
        }
        if (!n) break;
        q[n++] = 0;
        wr16(q + n, 1); wr16(q + n + 2, 1); n += 4;             /* type A, class IN */

        g_udp[sock].ready = 0;
        mac = next_hop_mac(g_dns, 1);
        if (!mac) break;
        udp_send(g_ip, g_dns, port, 53, q, n, mac);

        /* Wait for the reply to *this* query; a late answer to an earlier
         * attempt (different id) is discarded, not taken as a failure. */
        int got = 0;
        for (int t = 0; t < 2 * TICKS_PER_SEC && !got; t++) {
            if (g_udp[sock].ready) {
                if (g_udp[sock].len >= 12 && rd16(g_udp[sock].data) == id) got = 1;
                else g_udp[sock].ready = 0;
            }
            if (!got) net_wait_tick();
        }
        if (!got) continue;

        const uint8_t *r = g_udp[sock].data;
        size_t len = g_udp[sock].len;
        if ((r[3] & 15) != 0) {                                 /* e.g. no such name */
            terminal_printf("[NET] DNS: %s: server answered with error %u\n", hostname, r[3] & 15);
            rc = -2;
            break;
        }
        size_t pos = 12;
        for (int qd = rd16(r + 4); qd > 0 && pos < len; qd--) {
            while (pos < len && r[pos]) pos += (r[pos] & 0xC0) == 0xC0 ? 2 : (size_t)r[pos] + 1;
            pos += 5;
        }
        for (int an = rd16(r + 6); an > 0 && pos + 12 <= len; an--) {
            if ((r[pos] & 0xC0) == 0xC0) pos += 2;
            else { while (pos < len && r[pos]) pos += (size_t)r[pos] + 1; pos++; }
            if (pos + 10 > len) break;
            uint16_t type = rd16(r + pos), rdlen = rd16(r + pos + 8);
            pos += 10;
            if (type == 1 && rdlen == 4 && pos + 4 <= len) { *out_ip = rd32(r + pos); rc = 0; break; }
            pos += rdlen;
        }
        if (rc != 0) {
            terminal_printf("[NET] DNS: %s: no IPv4 address in the answer\n", hostname);
            rc = -2;
            break;
        }
    }
    g_udp[sock].port = 0;
    net_unlock();
    return rc;
}

/* Open a TCP connection. Returns a socket number, or -1. */
#define TCP_LOCAL_BASE 1000                     /* ids from here are local servers (kernel/linux.c) */
int tcp_connect(uint32_t ip, uint16_t port)
{
    if ((ip >> 24) == 127) {                    /* 127.x.x.x: a Linux program's server on this PC */
        int h = linux_local_connect(port);
        return h < 0 ? -1 : TCP_LOCAL_BASE + h;
    }
    if (!fw_allows(ip, port, 6)) return -1;     /* an outbound firewall rule */
    if (g_lock < 0 || !g_ip) return -1;
    net_lock();

    int id = -1;
    for (int i = 0; i < TCP_SOCKS; i++) if (!g_tcp[i].used) { id = i; break; }
    const uint8_t *mac = id >= 0 ? next_hop_mac(ip, 1) : NULL;
    uint8_t *rx = mac ? (uint8_t *)kmalloc(TCP_RXBUF) : NULL;
    if (!rx) { net_unlock(); return -1; }

    tcp_sock_t *s = &g_tcp[id];
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->rx = rx;
    s->rip = ip; s->rport = port;
    s->lport = g_next_port++;
    if (g_next_port < 49152) g_next_port = 49152;
    memcpy(s->mac, mac, 6);
    uint32_t iss = (uint32_t)g_kstate.uptime_ticks * 2654435761u + s->lport;
    s->snd_una = iss;
    s->snd_nxt = iss + 1;
    s->state = TCP_SYN_SENT;

    for (int attempt = 0; attempt < 4 && s->state == TCP_SYN_SENT && !s->reset; attempt++) {
        tcp_output(s, TCP_SYN, iss, NULL, 0);
        for (int t = 0; t < TICKS_PER_SEC && s->state == TCP_SYN_SENT && !s->reset; t++)
            net_wait_tick();
    }
    if (s->state != TCP_ESTABLISHED) {
        kfree(s->rx);
        s->used = 0;
        id = -1;
    }
    net_unlock();
    return id;
}

/* Send data; returns when all of it has been acknowledged. 0 on success. */
int tcp_send(int id, const void *data, size_t len)
{
    if (id >= TCP_LOCAL_BASE) return linux_local_send(id - TCP_LOCAL_BASE, data, len);
    if (id < 0 || id >= TCP_SOCKS) return -1;
    const uint8_t *p = (const uint8_t *)data;
    net_lock();
    tcp_sock_t *s = &g_tcp[id];
    int rc = (s->used && s->state == TCP_ESTABLISHED) ? 0 : -1;

    while (rc == 0 && len) {
        size_t n = len > TCP_MSS ? TCP_MSS : len;
        uint32_t seq = s->snd_nxt;
        s->snd_nxt = seq + (uint32_t)n;
        int acked = 0;
        for (int attempt = 0; attempt < 6 && !acked && !s->reset; attempt++) {
            tcp_output(s, TCP_ACK | TCP_PSH, seq, p, n);
            for (int t = 0; t < TICKS_PER_SEC && !s->reset; t++) {
                if (s->snd_una == s->snd_nxt) { acked = 1; break; }
                net_wait_tick();
            }
        }
        if (!acked) rc = -1;
        p += n; len -= n;
    }
    net_unlock();
    return rc;
}

/* Receive up to max bytes. Returns the count, 0 when the peer has closed
 * and everything was read, -1 on timeout or a broken connection. */
int tcp_recv(int id, void *buf, size_t max, int timeout_ms)
{
    if (id >= TCP_LOCAL_BASE) return linux_local_recv(id - TCP_LOCAL_BASE, buf, max, timeout_ms);
    if (id < 0 || id >= TCP_SOCKS) return -1;
    net_lock();
    tcp_sock_t *s = &g_tcp[id];
    uint64_t deadline = g_kstate.uptime_ticks + (uint64_t)timeout_ms / 10;

    while (s->used && !s->rx_len && !s->peer_fin && !s->reset && g_kstate.uptime_ticks < deadline)
        net_wait_tick();

    int n = -1;
    if (s->used && s->rx_len) {
        int was_full = s->rx_len > TCP_RXBUF - 2 * TCP_MSS;
        n = (int)(s->rx_len < max ? s->rx_len : max);
        for (int i = 0; i < n; i++)
            ((uint8_t *)buf)[i] = s->rx[(s->rx_head + (uint32_t)i) % TCP_RXBUF];
        s->rx_head = (s->rx_head + (uint32_t)n) % TCP_RXBUF;
        s->rx_len -= (uint32_t)n;
        if (was_full)                               /* tell the peer there is room again */
            tcp_output(s, TCP_ACK, s->snd_nxt, NULL, 0);
    } else if (s->used && s->peer_fin && !s->reset) {
        n = 0;
    }
    net_unlock();
    return n;
}

/* Interrupt a client request without waiting for its read timeout. The
 * receiver wakes on the next scheduler tick, observes reset/cancelled state,
 * and closes the socket on its own thread. Local Ollama connections use the
 * same cancellation path through the Linux-layer pipe pair. */
void tcp_abort(int id)
{
    if (id >= TCP_LOCAL_BASE) { linux_local_cancel(id - TCP_LOCAL_BASE); return; }
    if (id < 0 || id >= TCP_SOCKS || g_lock < 0) return;
    net_lock();
    if (g_tcp[id].used) {
        g_tcp[id].reset = 1;
        g_tcp[id].peer_fin = 1;
    }
    net_unlock();
}

/* What a Linux program's poll() needs: bit 1 = data to read, 2 = the peer
 * closed, 4 = the connection is gone (reset or never there). */
int tcp_pending(int id)
{
    if (id >= TCP_LOCAL_BASE) return linux_local_pending(id - TCP_LOCAL_BASE);
    if (id < 0 || id >= TCP_SOCKS || !g_tcp[id].used) return 4;
    tcp_sock_t *s = &g_tcp[id];
    return (s->rx_len ? 1 : 0) | (s->peer_fin ? 2 : 0) | (s->reset ? 4 : 0);
}

/* ---- datagram sockets for Linux programs ---- */
int udp_open(void)
{
    if (g_lock < 0) return -1;
    net_lock();
    int id = -1;
    for (int i = 0; i < LUDP_SOCKS; i++) if (!g_ludp[i].used) { id = i; break; }
    if (id >= 0) {
        memset(&g_ludp[id], 0, sizeof(g_ludp[id]));
        g_ludp[id].used = 1;
        g_ludp[id].port = g_next_port++;
        if (g_next_port < 49152) g_next_port = 49152;
    }
    net_unlock();
    return id;
}

void udp_close(int id)
{
    if (id < 0 || id >= LUDP_SOCKS) return;
    net_lock();
    g_ludp[id].used = 0;
    g_ludp[id].port = 0;
    net_unlock();
}

int udp_pending(int id)
{
    return id >= 0 && id < LUDP_SOCKS && g_ludp[id].used ? g_ludp[id].count : 0;
}

int udp_sendto(int id, uint32_t ip, uint16_t port, const void *data, size_t len)
{
    if (id < 0 || id >= LUDP_SOCKS || !g_ludp[id].used || !g_ip || len > 1472) return -1;
    if (!fw_allows(ip, port, 17)) return -1;    /* an outbound firewall rule */
    net_lock();
    const uint8_t *mac = next_hop_mac(ip, 1);
    int rc = mac ? udp_send(g_ip, ip, g_ludp[id].port, port, (const uint8_t *)data, len, mac) : -1;
    net_unlock();
    return rc < 0 ? -1 : (int)len;
}

/* One datagram (up to max bytes; the rest of it is dropped, as on Linux).
 * Returns its length, or -1 when none came within timeout_ms. */
int udp_recvfrom(int id, void *buf, size_t max, int timeout_ms, uint32_t *ip, uint16_t *port)
{
    if (id < 0 || id >= LUDP_SOCKS || !g_ludp[id].used) return -1;
    net_lock();
    uint64_t deadline = g_kstate.uptime_ticks + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) / 10;
    while (g_ludp[id].used && !g_ludp[id].count && g_kstate.uptime_ticks < deadline)
        net_wait_tick();
    int n = -1;
    if (g_ludp[id].used && g_ludp[id].count) {
        int h = g_ludp[id].head;
        n = g_ludp[id].q[h].len < max ? g_ludp[id].q[h].len : (int)max;
        memcpy(buf, g_ludp[id].q[h].data, (size_t)n);
        if (ip) *ip = g_ludp[id].q[h].sip;
        if (port) *port = g_ludp[id].q[h].sport;
        g_ludp[id].head = (h + 1) % LUDP_QUEUE;
        g_ludp[id].count--;
    }
    net_unlock();
    return n;
}

/* UTC from an internet time server (SNTP, RFC 4330). */
int ntp_utc(int64_t *utc)
{
    static const char *const servers[] = { "pool.ntp.org", "time.google.com", "time.cloudflare.com" };
    for (int i = 0; i < 3; i++) {
        uint32_t ip;
        if (dns_resolve(servers[i], &ip) != 0) continue;
        int s = udp_open();
        if (s < 0) return -1;
        uint8_t pkt[48] = { 0x23 };                 /* version 4, client */
        int n = -1;
        for (int attempt = 0; attempt < 2 && n < 48; attempt++) {
            udp_sendto(s, ip, 123, pkt, sizeof(pkt));
            uint8_t r[64];
            n = udp_recvfrom(s, r, sizeof(r), 3000, NULL, NULL);
            if (n >= 48 && (r[0] & 7) == 4) {
                uint32_t sec = (uint32_t)r[40] << 24 | (uint32_t)r[41] << 16 | (uint32_t)r[42] << 8 | r[43];
                if (sec) { udp_close(s); *utc = (int64_t)sec - 2208988800LL; return 0; }
            }
            n = -1;
        }
        udp_close(s);
    }
    return -1;
}

void tcp_close(int id)
{
    if (id >= TCP_LOCAL_BASE) { linux_local_close(id - TCP_LOCAL_BASE); return; }
    if (id < 0 || id >= TCP_SOCKS) return;
    net_lock();
    tcp_sock_t *s = &g_tcp[id];
    if (s->used) {
        if (s->state == TCP_ESTABLISHED && !s->reset) {
            uint32_t seq = s->snd_nxt;
            s->snd_nxt++;
            s->state = TCP_FIN_SENT;
            tcp_output(s, TCP_FIN | TCP_ACK, seq, NULL, 0);
            for (int t = 0; t < TICKS_PER_SEC && s->snd_una != s->snd_nxt && !s->reset; t++)
                net_wait_tick();
        }
        kfree(s->rx);
        s->used = 0;
    }
    net_unlock();
}

/*
 * HTTP GET. Stores the whole response (status line, headers, blank line,
 * body) in buf and NUL-terminates it. Returns the number of bytes, or a
 * negative code: -1 bad URL, -2 name not found, -3 could not connect,
 * -4 send failed, -5 https is not supported.
 */
int http_get(const char *url, void *buf, size_t max)
{
    char host[128], req[512];
    uint16_t port = 80;
    uint32_t ip;

    if (strncmp(url, "https://", 8) == 0) return -5;
    if (strncmp(url, "http://", 7) == 0) url += 7;

    size_t h = 0;
    while (url[h] && url[h] != '/' && url[h] != ':' && h < sizeof(host) - 1) { host[h] = url[h]; h++; }
    host[h] = 0;
    const char *p = url + h;
    if (!h || max < 2) return -1;
    if (*p == ':') {
        uint32_t v = 0;
        for (p++; *p >= '0' && *p <= '9'; p++) v = v * 10 + (uint32_t)(*p - '0');
        if (!v || v > 65535) return -1;
        port = (uint16_t)v;
    }
    const char *path = *p ? p : "/";

    if (dns_resolve(host, &ip) != 0) return -2;
    int s = tcp_connect(ip, port);
    if (s < 0) return -3;

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: JARVIS-OS/1.0\r\nConnection: close\r\n\r\n",
             path, host);
    if (tcp_send(s, req, strlen(req)) != 0) { tcp_close(s); return -4; }

    size_t total = 0;
    for (;;) {
        int n = tcp_recv(s, (uint8_t *)buf + total, max - 1 - total, 15000);
        if (n <= 0) break;
        total += (size_t)n;
        if (total >= max - 1) break;
    }
    tcp_close(s);
    ((char *)buf)[total] = 0;
    return (int)total;
}

/* ==========================================================================
 * Network commands (ping, nslookup, http, scan)
 *
 * Each runs as its own kernel process so the desktop stays responsive while
 * it waits on the network; output goes to the Terminal.
 * ========================================================================== */
static char g_cmd[200];
static volatile int g_cmd_busy = 0;
static char g_http_buf[262144];

static void nprint(const char *text)
{
    user_console_write(text, strlen(text));
}

static void cmd_ping(const char *host)
{
    char line[128], ips[16];
    uint32_t ip;
    if (dns_resolve(host, &ip) != 0) { nprint("ping: cannot resolve that name\n"); return; }
    net_format_ip(ip, ips, sizeof(ips));
    int ok = 0;
    for (int i = 0; i < 4; i++) {
        int ms = net_ping(ip, 1500);
        if (ms >= 0) { snprintf(line, sizeof(line), "Reply from %s: time %s%d ms\n", ips, ms == 0 ? "<" : "", ms == 0 ? 10 : ms); ok++; }
        else         snprintf(line, sizeof(line), "Request to %s timed out\n", ips);
        nprint(line);
        kthread_sleep(50);
    }
    snprintf(line, sizeof(line), "%d of 4 replies received\n", ok);
    nprint(line);
}

static void cmd_http(char *args)
{
    char line[160];
    char *file = strchr(args, ' ');
    if (file) { *file++ = 0; while (*file == ' ') file++; }

    int n = http_get(args, g_http_buf, sizeof(g_http_buf));
    if (n < 0) {
        static const char *const why[] = { "", "bad address", "name not found", "could not connect",
                                           "connection lost", "https is not supported (no TLS yet)" };
        snprintf(line, sizeof(line), "http: %s\n", why[-n <= 5 ? -n : 1]);
        nprint(line);
        return;
    }

    char *body = strstr(g_http_buf, "\r\n\r\n");
    char *eol = strstr(g_http_buf, "\r\n");
    if (eol) {                                      /* status line */
        size_t l = (size_t)(eol - g_http_buf) < 100 ? (size_t)(eol - g_http_buf) : 100;
        memcpy(line, g_http_buf, l); line[l] = '\n'; line[l + 1] = 0;
        nprint(line);
    }
    body = body ? body + 4 : g_http_buf;
    size_t blen = (size_t)n - (size_t)(body - g_http_buf);

    if (file && *file) {
        char path[160];
        if (file[0] == '/') snprintf(path, sizeof(path), "%s", file);
        else                snprintf(path, sizeof(path), "/kryzen/data/%s", file);
        int rc = vfs_write_file(path, body, blen);
        snprintf(line, sizeof(line), rc == 0 ? "Saved %u bytes to %s\n" : "Could not save %u bytes to %s\n",
                 (unsigned)blen, path);
        nprint(line);
    } else {
        size_t show = blen < 1200 ? blen : 1200;
        for (size_t i = 0; i < show; i++) if (body[i] == '\r') body[i] = ' ';
        user_console_write(body, show);
        snprintf(line, sizeof(line), "\n[%u bytes received%s]\n", (unsigned)blen,
                 blen > show ? ", first 1200 shown" : "");
        nprint(line);
    }
}

/* Ask every address on the local network who is there (ARP sweep). */
static void cmd_scan(void)
{
    static const uint8_t zero[6] = { 0 };
    char line[96], ips[16];
    if (!g_ip) { nprint("scan: no network address yet\n"); return; }

    uint32_t net = g_ip & g_mask, hosts = ~g_mask;
    if (hosts > 254) hosts = 254;
    net_lock();
    for (uint32_t h = 1; h <= hosts; h++) {
        if ((net | h) != g_ip) arp_send(1, MAC_BROADCAST, zero, net | h);
        if (h % 16 == 0) net_wait_tick();
    }
    for (int t = 0; t < TICKS_PER_SEC; t++) net_wait_tick();

    int found = 0;
    for (int i = 0; i < ARP_CACHE; i++) {
        if (!g_arp[i].valid) continue;
        net_format_ip(g_arp[i].ip, ips, sizeof(ips));
        snprintf(line, sizeof(line), "  %s  %02x:%02x:%02x:%02x:%02x:%02x%s\n", ips,
                 g_arp[i].mac[0], g_arp[i].mac[1], g_arp[i].mac[2], g_arp[i].mac[3],
                 g_arp[i].mac[4], g_arp[i].mac[5], g_arp[i].ip == g_gw ? "  (gateway)" : "");
        net_unlock(); nprint(line); net_lock();
        found++;
    }
    net_unlock();
    snprintf(line, sizeof(line), "%d device(s) answered on the local network\n", found);
    nprint(line);
}

static void net_command_process(void)
{
    char *args = strchr(g_cmd, ' ');
    if (args) { *args++ = 0; while (*args == ' ') args++; } else args = g_cmd + strlen(g_cmd);

    if (g_lock < 0) {
        nprint("No network adapter.\n");
    } else if (!g_ip) {
        nprint("Not connected: no address from DHCP yet.\n");
    } else if (strcmp(g_cmd, "ping") == 0 && *args) {
        cmd_ping(args);
    } else if (strcmp(g_cmd, "nslookup") == 0 && *args) {
        char line[160], ips[16];
        uint32_t ip;
        if (dns_resolve(args, &ip) == 0) { net_format_ip(ip, ips, sizeof(ips)); snprintf(line, sizeof(line), "%s has address %s\n", args, ips); }
        else snprintf(line, sizeof(line), "%s: name not found\n", args);
        nprint(line);
    } else if (strcmp(g_cmd, "http") == 0 && *args) {
        cmd_http(args);
    } else if (strcmp(g_cmd, "scan") == 0) {
        cmd_scan();
    } else {
        nprint("usage: ping <host> | nslookup <host> | http <url> [file] | scan\n");
    }
    g_cmd_busy = 0;
}

/* Start a network command in the background. Returns 0, or -1 if one is
 * already running. */
int net_command_start(const char *cmdline)
{
    static uint32_t worker_pid = 0;
    if (g_cmd_busy && proc_exists(worker_pid)) return -1;   /* (a killed worker frees the slot) */
    g_cmd_busy = 1;
    strncpy(g_cmd, cmdline, sizeof(g_cmd) - 1);
    g_cmd[sizeof(g_cmd) - 1] = 0;
    worker_pid = proc_spawn("net-cmd", net_command_process, PRIO_USER, 0);
    if (!worker_pid) {
        g_cmd_busy = 0;
        return -1;
    }
    return 0;
}

void security_net_scan(const char *cidr)
{
    (void)cidr;                     /* the local network is always what is scanned */
    net_command_start("scan");
}

/* ==========================================================================
 * Fixed (static) IPv4 address and DNS server (Control Panel > Network
 * Connections > IPv4 properties). Kept in HKLM\System\Kryzen OS\Network so
 * the choice belongs to the PC, not to one account; net_config_load()
 * applies it at start-up.
 * ========================================================================== */
#define NET_REG "HKLM\\System\\Kryzen OS\\Network"

static int mask_contiguous(uint32_t m)
{
    uint32_t inv = ~m;
    return m && (inv & (inv + 1)) == 0;
}

/* Under the lock. */
static void net_static_apply_locked(void)
{
    if (!g_static_on || g_offline || g_adapter_off) return;
    g_ip = g_static_ip;
    g_mask = g_static_mask;
    g_gw = g_static_gw;
    g_dns = g_dns_fixed ? g_dns_fixed : g_static_gw;
    g_dhcp_state = DHCP_STATIC;
    for (int i = 0; i < ARP_CACHE; i++) g_arp[i].valid = 0;
    char a[16];
    net_format_ip(g_ip, a, sizeof(a));
    terminal_printf("[NET] fixed address %s (no DHCP)\n", a);
}

static void net_config_apply(void)
{
    if (g_lock < 0) return;
    net_lock();
    if (g_static_on) {
        if (!g_offline && !g_adapter_off) net_static_apply_locked();
    } else if (g_dhcp_state == DHCP_STATIC) {               /* back to DHCP */
        g_ip = 0;
        g_dhcp_state = DHCP_IDLE;
    } else {
        g_dns = g_dns_fixed ? g_dns_fixed : g_dhcp_dns ? g_dhcp_dns : g_dns;
    }
    net_unlock();
}

void net_config_get(net_config_t *out)
{
    memset(out, 0, sizeof(*out));
    out->use_static = g_static_on;
    out->ip = g_static_ip;
    out->mask = g_static_mask;
    out->gateway = g_static_gw;
    out->dns = g_dns_fixed;
}

static uint32_t reg_ip(const char *name)
{
    char v[24];
    uint32_t ip = 0;
    if (reg_get_text(NET_REG, name, v, sizeof(v)) == 0) parse_ip(v, &ip);
    return ip;
}

void net_config_load(void)
{
    char v[16] = "";
    reg_get_text(NET_REG, "Mode", v, sizeof(v));
    g_static_ip = reg_ip("Address");
    g_static_mask = reg_ip("SubnetMask");
    g_static_gw = reg_ip("Gateway");
    g_dns_fixed = reg_ip("DnsServer");
    g_static_on = !strcmp(v, "static") && g_static_ip && mask_contiguous(g_static_mask);
    net_config_apply();
}

/* Empty texts mean "not given". The address and mask are needed for a fixed
 * address; the gateway, when given, must be on the same network. */
int net_config_set(int use_static, const char *ip, const char *mask, const char *gw, const char *dns, char *err, size_t n)
{
    uint32_t a = 0, m = 0, g = 0, d = 0;
    if (dns && dns[0] && !parse_ip(dns, &d)) { snprintf(err, n, "The DNS server must be an address like 1.1.1.1"); return -1; }
    if (use_static) {
        if (!ip || !parse_ip(ip, &a) || !a) { snprintf(err, n, "Type the IP address as four numbers, e.g. 192.168.1.50"); return -1; }
        if (!mask || !parse_ip(mask, &m) || !mask_contiguous(m)) { snprintf(err, n, "The subnet mask is not valid (e.g. 255.255.255.0)"); return -1; }
        if ((a & ~m) == 0 || (a & ~m) == ~m) { snprintf(err, n, "That address is the network's own or its broadcast address"); return -1; }
        if (gw && gw[0]) {
            if (!parse_ip(gw, &g)) { snprintf(err, n, "The gateway must be an address like 192.168.1.1"); return -1; }
            if ((g & m) != (a & m)) { snprintf(err, n, "The gateway is not on the same network as the address"); return -1; }
        }
    }
    char t[16];
    reg_open_key(NET_REG, 1);
    reg_set_sz(NET_REG, "Mode", use_static ? "static" : "dhcp");
    net_format_ip(a, t, sizeof(t)); reg_set_sz(NET_REG, "Address", a ? t : "");
    net_format_ip(m, t, sizeof(t)); reg_set_sz(NET_REG, "SubnetMask", m ? t : "");
    net_format_ip(g, t, sizeof(t)); reg_set_sz(NET_REG, "Gateway", g ? t : "");
    net_format_ip(d, t, sizeof(t)); reg_set_sz(NET_REG, "DnsServer", d ? t : "");
    if (reg_flush_checked() != 0) { snprintf(err, n, "The setting could not be saved"); return -1; }
    int was_static = g_static_on;
    g_static_on = use_static;
    g_static_ip = a; g_static_mask = m; g_static_gw = g; g_dns_fixed = d;
    if (use_static && g_lock >= 0) { net_lock(); g_dhcp_state = DHCP_IDLE; net_unlock(); }
    if (!use_static && was_static) { net_lock(); g_ip = 0; g_dhcp_state = DHCP_IDLE; net_unlock(); }
    net_config_apply();
    return 0;
}

int net_is_static(void) { return g_static_on; }

/* ==========================================================================
 * Firewall (Control Panel > Firewall)
 *
 * Kryzen's network stack accepts no incoming connections at all: it has no
 * listening TCP sockets, and Linux servers listen on 127.0.0.1 only. What
 * reaches the PC from outside is answers to connections it opened, and
 * pings, which the firewall may refuse. Outbound rules block a program, an
 * address, a port or a mix of them, for TCP, UDP or both; every block is
 * counted and logged ([FIREWALL] lines in the kernel log, Event Viewer).
 * Kept in HKLM\System\Kryzen OS\Firewall.
 * ========================================================================== */
#define FW_REG "HKLM\\System\\Kryzen OS\\Firewall"
static fw_rule_t g_fw[FW_RULES_MAX];
static int g_fw_count, g_fw_on = 1, g_fw_ping = 1, g_fw_loaded;
static uint32_t g_fw_blocked, g_fw_pings;
static char g_fw_log[8][96];
static int g_fw_log_n;

static void fw_note(const char *what)
{
    snprintf(g_fw_log[g_fw_log_n % 8], sizeof(g_fw_log[0]), "%s", what);
    g_fw_log_n++;
    terminal_printf("[FIREWALL] %s\n", what);
}

static int fw_ping_blocked(void)
{
    if (!g_fw_on || g_fw_ping) return 0;
    g_fw_pings++;
    return 1;
}

static int fw_allows(uint32_t ip, uint16_t port, int proto)
{
    if (!g_fw_on) return 1;
    const char *prog = proc_current_name();
    for (int i = 0; i < g_fw_count; i++) {
        const fw_rule_t *r = &g_fw[i];
        if (!r->enabled) continue;
        if (r->proto && r->proto != proto) continue;
        if (r->ip && r->ip != ip) continue;
        if (r->port && r->port != port) continue;
        if (r->program[0] && (!prog || strcmp(r->program, prog))) continue;
        char a[16], line[96];
        net_format_ip(ip, a, sizeof(a));
        snprintf(line, sizeof(line), "blocked %s -> %s:%u (%s)", prog && prog[0] ? prog : "system", a, port, r->name);
        g_fw_blocked++;
        fw_note(line);
        return 0;
    }
    return 1;
}

static void fw_save(void)
{
    char v[160], name[16];
    reg_open_key(FW_REG, 1);
    reg_set_sz(FW_REG, "Enabled", g_fw_on ? "1" : "0");
    reg_set_sz(FW_REG, "AnswerPing", g_fw_ping ? "1" : "0");
    for (int i = 0; i < FW_RULES_MAX; i++) {
        snprintf(name, sizeof(name), "Rule%d", i);
        if (i >= g_fw_count) { reg_delete_value(FW_REG, name); continue; }
        const fw_rule_t *r = &g_fw[i];
        char a[16];
        net_format_ip(r->ip, a, sizeof(a));
        snprintf(v, sizeof(v), "%d|%d|%s|%u|%s|%s", r->enabled, r->proto, r->ip ? a : "", r->port, r->program, r->name);
        reg_set_sz(FW_REG, name, v);
    }
    reg_flush_checked();
}

void fw_load(void)
{
    char v[160], name[16];
    g_fw_loaded = 1;
    if (reg_get_text(FW_REG, "Enabled", v, sizeof(v)) == 0) g_fw_on = v[0] != '0';
    if (reg_get_text(FW_REG, "AnswerPing", v, sizeof(v)) == 0) g_fw_ping = v[0] != '0';
    g_fw_count = 0;
    for (int i = 0; i < FW_RULES_MAX; i++) {
        snprintf(name, sizeof(name), "Rule%d", i);
        if (reg_get_text(FW_REG, name, v, sizeof(v)) != 0) break;
        fw_rule_t r;
        memset(&r, 0, sizeof(r));
        char *f[6] = { v, 0, 0, 0, 0, 0 };
        int k = 1;
        for (char *c = v; *c && k < 6; c++) if (*c == '|') { *c = 0; f[k++] = c + 1; }
        if (k < 6) continue;
        r.enabled = f[0][0] == '1';
        r.proto = (uint8_t)(f[1][0] == '6' ? 6 : f[1][0] == '1' ? 17 : 0);
        if (f[2][0]) parse_ip(f[2], &r.ip);
        for (const char *c = f[3]; *c >= '0' && *c <= '9'; c++) r.port = (uint16_t)(r.port * 10 + (*c - '0'));
        snprintf(r.program, sizeof(r.program), "%s", f[4]);
        snprintf(r.name, sizeof(r.name), "%s", f[5]);
        g_fw[g_fw_count++] = r;
    }
}

int  fw_enabled(void)          { return g_fw_on; }
void fw_set_enabled(int on)    { g_fw_on = on ? 1 : 0; fw_save(); fw_note(on ? "firewall turned on" : "firewall turned off"); }
int  fw_ping_allowed(void)     { return g_fw_ping; }
void fw_set_ping_allowed(int on) { g_fw_ping = on ? 1 : 0; fw_save(); }
int  fw_rule_count(void)       { return g_fw_count; }
uint32_t fw_blocked_count(void) { return g_fw_blocked; }
uint32_t fw_pings_refused(void) { return g_fw_pings; }

int fw_rule_get(int i, fw_rule_t *out)
{
    if (i < 0 || i >= g_fw_count) return -1;
    *out = g_fw[i];
    return 0;
}

/* "a.b.c.d", a host name (looked up now), or "" for any address. */
int fw_rule_add(const char *name, const char *program, const char *host, int port, int proto, char *err, size_t n)
{
    fw_rule_t r;
    memset(&r, 0, sizeof(r));
    if (g_fw_count >= FW_RULES_MAX) { snprintf(err, n, "There are already %d rules", FW_RULES_MAX); return -1; }
    if (port < 0 || port > 65535) { snprintf(err, n, "A port is a number from 1 to 65535"); return -1; }
    if (host && host[0] && !parse_ip(host, &r.ip)) {
        if (dns_resolve(host, &r.ip) != 0 || !r.ip) { snprintf(err, n, "%s could not be found (is the PC online?)", host); return -1; }
    }
    if (!r.ip && !port && !(program && program[0])) {
        snprintf(err, n, "Give a program, an address or a port: a rule for everything would cut the PC off");
        return -1;
    }
    r.enabled = 1;
    r.proto = (uint8_t)(proto == 6 || proto == 17 ? proto : 0);
    r.port = (uint16_t)port;
    snprintf(r.program, sizeof(r.program), "%s", program ? program : "");
    if (name && name[0]) snprintf(r.name, sizeof(r.name), "%s", name);
    else if (program && program[0]) snprintf(r.name, sizeof(r.name), "Block %s", program);
    else if (host && host[0]) snprintf(r.name, sizeof(r.name), "Block %s", host);
    else snprintf(r.name, sizeof(r.name), "Block port %d", port);
    g_fw[g_fw_count++] = r;
    fw_save();
    return 0;
}

int fw_rule_remove(int i)
{
    if (i < 0 || i >= g_fw_count) return -1;
    for (int k = i; k + 1 < g_fw_count; k++) g_fw[k] = g_fw[k + 1];
    g_fw_count--;
    fw_save();
    return 0;
}

int fw_rule_toggle(int i)
{
    if (i < 0 || i >= g_fw_count) return -1;
    g_fw[i].enabled = !g_fw[i].enabled;
    fw_save();
    return 0;
}

int fw_log_get(char *out, size_t n)
{
    out[0] = 0;
    int have = g_fw_log_n < 8 ? g_fw_log_n : 8;
    size_t o = 0;
    for (int k = 0; k < have; k++) {
        int w = snprintf(out + o, n - o, "%s\n", g_fw_log[(g_fw_log_n - 1 - k) % 8]);
        if (w < 0 || o + (size_t)w >= n) break;
        o += (size_t)w;
    }
    return have;
}
