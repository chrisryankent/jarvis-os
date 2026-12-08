/*
 * JARVIS AI OS — Intel High Definition Audio (drivers/hda.c)
 *
 * The sound hardware of almost every PC since 2006: an HDA controller with
 * one or more codecs (Realtek ALC..., Conexant, IDT, plus HDMI audio). This
 * driver gives the speech pipeline what AC97 gives it in a VM: speaker output
 * and microphone input at 16 kHz mono. drivers/audio.c uses it when there is
 * no AC97 chip.
 *
 *   controller  reset, CORB/RIRB command rings (immediate commands if those
 *               do not answer), one output and one input stream descriptor,
 *               polled (no interrupts)
 *   codec       the first codec with an analog output: speaker, headphone
 *               and line-out pins are each routed to a DAC through the
 *               codec's connection lists (mixers / selectors unmuted on the
 *               way, EAPD on); the microphone is the built-in one if there
 *               is one, else the mic jack, routed to an ADC
 *   format      48 kHz 16-bit in hardware (every codec has it); 16 kHz for
 *               the rest of the OS: x3 on the way out, /3 on the way in
 *
 * Not done: jack sensing (speaker and headphones play together), HDMI audio,
 * codec-specific fix-ups. A codec whose paths cannot be found is reported
 * and left alone.
 */
#include "../kernel/kernel.h"
#include <string.h>
#include <stdio.h>

/* ---- controller registers ---- */
#define GCAP      0x00
#define GCTL      0x08
#define STATESTS  0x0E
#define INTCTL    0x20
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RINTCNT   0x5A
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
#define ICOI      0x60
#define ICII      0x64
#define ICIS      0x68
#define SD_BASE   0x80
#define SD_CTL    0x00
#define SD_STS    0x03
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C

/* ---- codec verbs ---- */
#define V_GET_PARAM      0xF00
#define V_GET_CONN_LIST  0xF02
#define V_SET_CONN_SEL   0x701
#define V_SET_POWER      0x705
#define V_SET_STREAM     0x706
#define V_SET_PIN_CTL    0x707
#define V_SET_EAPD       0x70C
#define V_GET_CONFIG     0xF1C
#define P_NODE_COUNT     0x04
#define P_FG_TYPE        0x05
#define P_WIDGET_CAPS    0x09
#define P_PIN_CAPS       0x0C
#define P_IN_AMP_CAPS    0x0D
#define P_CONN_LEN       0x0E
#define P_OUT_AMP_CAPS   0x12

enum { W_DAC = 0, W_ADC = 1, W_MIXER = 2, W_SELECTOR = 3, W_PIN = 4 };

#define RATE_HW      48000
#define PERIODS      32
#define PERIOD_FR    4800                       /* 100 ms at 48 kHz */
#define OUT_CH       2
#define RING_FR      (PERIODS * PERIOD_FR)
#define LEAD_FR      (RATE_HW * 3 / 2)          /* keep 1.5 s queued */
#define PLAY_MAX     (16000 * 90)               /* 16 kHz frames */

static volatile uint8_t *mmio;
static int g_ok, g_mic_ok, g_cad = -1, g_single_cmd;
static int g_iss, g_oss;
static uint32_t *corb, *rirb;
static uint64_t corb_phys, rirb_phys;
static uint16_t rirb_rp;
static int g_volume = 80;

typedef struct { uint64_t addr; uint32_t len; uint32_t ioc; } __attribute__((packed)) bdl_t;
static bdl_t *out_bdl, *in_bdl;
static int16_t *out_ring, *in_ring;
static uint64_t out_bdl_phys, in_bdl_phys, out_ring_phys, in_ring_phys;
static int g_in_ch = 2;

/* ---- MMIO ---- */
static uint32_t r32(uint32_t o) { return *(volatile uint32_t *)(mmio + o); }
static uint16_t r16(uint32_t o) { return *(volatile uint16_t *)(mmio + o); }
static uint8_t  r8(uint32_t o)  { return *(volatile uint8_t *)(mmio + o); }
static void w32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(mmio + o) = v; }
static void w16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(mmio + o) = v; }
static void w8(uint32_t o, uint8_t v)   { *(volatile uint8_t *)(mmio + o) = v; }

static void udelay(int us) { while (us-- > 0) __asm__ volatile("outb %%al, $0x80" ::: "memory"); }

static int wait_bits(uint32_t off, int width, uint32_t mask, uint32_t want, int us)
{
    for (int i = 0; i < us; i += 10) {
        uint32_t v = width == 8 ? r8(off) : width == 16 ? r16(off) : r32(off);
        if ((v & mask) == want) return 0;
        udelay(10);
    }
    return -1;
}

static uint32_t sd(int index) { return SD_BASE + 0x20u * (uint32_t)index; }

/* ==========================================================================
 * Commands to the codec
 * ========================================================================== */
static int cmd_immediate(uint32_t c, uint32_t *resp)
{
    if (wait_bits(ICIS, 16, 1, 0, 1000) != 0) return -1;
    w16(ICIS, 2);                                   /* clear "response valid" */
    w32(ICOI, c);
    w16(ICIS, 1);
    if (wait_bits(ICIS, 16, 3, 2, 10000) != 0) return -1;
    *resp = r32(ICII);
    w16(ICIS, 2);
    return 0;
}

static int cmd_send(uint32_t c, uint32_t *resp)
{
    if (g_single_cmd) return cmd_immediate(c, resp);
    uint16_t wp = (uint16_t)((r16(CORBWP) + 1) & 0xFF);
    corb[wp] = c;
    __asm__ volatile("mfence" ::: "memory");
    w16(CORBWP, wp);
    for (int i = 0; i < 10000; i++) {                /* up to ~100 ms */
        uint16_t hw = r16(RIRBWP) & 0xFF;
        while (rirb_rp != hw) {
            rirb_rp = (uint16_t)((rirb_rp + 1) & 0xFF);
            uint32_t r = rirb[rirb_rp * 2], ex = rirb[rirb_rp * 2 + 1];
            w8(RIRBSTS, 5);
            if (ex & 0x10) continue;                 /* unsolicited event */
            *resp = r;
            return 0;
        }
        udelay(10);
    }
    terminal_printf("[HDA] No answer to 0x%x: corb wp %u rp %u ctl %x, rirb wp %u sts %x ctl %x (read %u)\n", c,
                    r16(CORBWP), r16(CORBRP), r8(CORBCTL), r16(RIRBWP), r8(RIRBSTS), r8(RIRBCTL), rirb_rp);
    return -1;
}

/* verb: 12-bit verb with an 8-bit payload, or a 4-bit verb (0x2 format,
 * 0x3 amp) with a 16-bit payload. */
static uint32_t verb(int nid, uint32_t v, uint32_t payload)
{
    uint32_t c = (uint32_t)g_cad << 28 | (uint32_t)(nid & 0x7F) << 20;
    c |= v <= 0xF ? (v << 16 | (payload & 0xFFFF)) : (v << 8 | (payload & 0xFF));
    uint32_t r = 0;
    if (cmd_send(c, &r) != 0) return 0xFFFFFFFFu;
    return r;
}
static uint32_t param(int nid, int p) { return verb(nid, V_GET_PARAM, (uint32_t)p); }

/* ==========================================================================
 * Codec graph
 * ========================================================================== */
#define MAX_NODES 128
#define MAX_CONN  16
typedef struct {
    int type;
    uint32_t caps, pincaps, config;
    int nconn;
    uint8_t conn[MAX_CONN];
} node_t;
static node_t g_n[MAX_NODES];
static int g_afg, g_first, g_count;
static uint32_t g_afg_in_amp, g_afg_out_amp;

static node_t *node(int nid) { return nid >= g_first && nid < g_first + g_count && nid < MAX_NODES ? &g_n[nid] : NULL; }

static void read_connections(int nid, node_t *w)
{
    w->nconn = 0;
    if (!(w->caps & (1u << 8))) return;
    uint32_t cl = param(nid, P_CONN_LEN);
    if (cl == 0xFFFFFFFFu) return;
    int len = (int)(cl & 0x7F), lng = (int)(cl >> 7 & 1);
    int per = lng ? 2 : 4, bits = lng ? 16 : 8;
    int prev = 0;
    for (int i = 0; i < len && w->nconn < MAX_CONN; i += per) {
        uint32_t e = verb(nid, V_GET_CONN_LIST, (uint32_t)i);
        for (int k = 0; k < per && i + k < len && w->nconn < MAX_CONN; k++) {
            uint32_t v = e >> (k * bits) & (lng ? 0xFFFF : 0xFF);
            int range = (int)(v >> (bits - 1) & 1);
            int id = (int)(v & (lng ? 0x7FFF : 0x7F));
            if (range && prev) for (int x = prev + 1; x <= id && w->nconn < MAX_CONN; x++) w->conn[w->nconn++] = (uint8_t)x;
            else w->conn[w->nconn++] = (uint8_t)id;
            prev = id;
        }
    }
}

static int scan_codec(void)
{
    uint32_t nc = param(0, P_NODE_COUNT);
    if (nc == 0xFFFFFFFFu) return -1;
    int start = (int)(nc >> 16 & 0xFF), count = (int)(nc & 0xFF);
    g_afg = -1;
    for (int i = start; i < start + count; i++)
        if ((param(i, P_FG_TYPE) & 0xFF) == 1) { g_afg = i; break; }
    if (g_afg < 0) return -1;
    verb(g_afg, V_SET_POWER, 0);                         /* D0 */
    udelay(200);
    nc = param(g_afg, P_NODE_COUNT);
    g_first = (int)(nc >> 16 & 0xFF);
    g_count = (int)(nc & 0xFF);
    if (g_first + g_count > MAX_NODES) g_count = MAX_NODES - g_first;
    g_afg_in_amp = param(g_afg, P_IN_AMP_CAPS);
    g_afg_out_amp = param(g_afg, P_OUT_AMP_CAPS);
    for (int nid = g_first; nid < g_first + g_count; nid++) {
        node_t *w = &g_n[nid];
        memset(w, 0, sizeof(*w));
        w->caps = param(nid, P_WIDGET_CAPS);
        w->type = (int)(w->caps >> 20 & 0xF);
        if (w->type == W_PIN) {
            w->pincaps = param(nid, P_PIN_CAPS);
            w->config = verb(nid, V_GET_CONFIG, 0);
        }
        read_connections(nid, w);
        if (w->caps & (1u << 10)) verb(nid, V_SET_POWER, 0);
    }
    return 0;
}

/* Pin default configuration */
static int pin_device(const node_t *w)       { return (int)(w->config >> 20 & 0xF); }
static int pin_connectivity(const node_t *w) { return (int)(w->config >> 30 & 3); }   /* 0 jack, 1 none, 2 fixed, 3 both */

/* Path from `from` to a node of `want_type` (or exactly `want_nid`), through
 * mixers and selectors. path[0] = from, path[depth] = the target. */
static int find_path(int from, int want_type, int want_nid, int *path, int *sel, int depth)
{
    node_t *w = node(from);
    if (!w || depth > 5) return -1;
    path[depth] = from;
    if (depth > 0 && (want_nid ? from == want_nid : w->type == want_type)) return depth;
    if (depth > 0 && w->type != W_MIXER && w->type != W_SELECTOR) return -1;
    for (int i = 0; i < w->nconn; i++) {
        int seen = 0;
        for (int d = 0; d <= depth; d++) if (path[d] == w->conn[i]) seen = 1;
        if (seen) continue;
        sel[depth] = i;
        int r = find_path(w->conn[i], want_type, want_nid, path, sel, depth + 1);
        if (r > 0) return r;
    }
    return -1;
}

static uint32_t amp_caps(int nid, int out)
{
    node_t *w = node(nid);
    if (w && (w->caps & (1u << 3))) return param(nid, out ? P_OUT_AMP_CAPS : P_IN_AMP_CAPS);
    return out ? g_afg_out_amp : g_afg_in_amp;
}

/* Unmute an amp at its 0 dB step (or `boost` steps above it, for the mic). */
static void amp_on(int nid, int out, int index, int boost)
{
    node_t *w = node(nid);
    if (!w || !(w->caps & (out ? (1u << 2) : (1u << 1)))) return;
    uint32_t c = amp_caps(nid, out);
    int offset = (int)(c & 0x7F), steps = (int)(c >> 8 & 0x7F);
    int gain = offset + boost;
    if (gain > steps) gain = steps;
    uint32_t p = (out ? 0x8000u : 0x4000u) | 0x3000u | (uint32_t)(index & 15) << 8 | (uint32_t)gain;
    verb(nid, 0x3, p);
}

static void setup_path(const int *path, const int *sel, int len, int output)
{
    /* path[0] is the pin (output) or the ADC (input); path[len] the DAC or the pin */
    for (int d = 0; d < len; d++) {
        node_t *w = node(path[d]);
        if (!w) continue;
        if (w->nconn > 1 && w->type != W_MIXER) verb(path[d], V_SET_CONN_SEL, (uint32_t)sel[d]);
        if (w->type == W_MIXER) amp_on(path[d], 0, sel[d], 0);          /* the input taken */
        else if (d > 0 || !output) amp_on(path[d], 0, sel[d], 0);
        amp_on(path[d], 1, 0, 0);
    }
    amp_on(path[len], 1, 0, 0);                                         /* DAC out / mic pin */
}

static int g_dacs[4], g_ndacs, g_adc = -1;

static int setup_outputs(void)
{
    int routed = 0;
    g_ndacs = 0;
    for (int pass = 0; pass < 3; pass++) {               /* speakers, then headphones, then line outs */
        static const int order[3] = { 1, 2, 0 };
        for (int nid = g_first; nid < g_first + g_count; nid++) {
            node_t *w = node(nid);
            if (!w || w->type != W_PIN || pin_connectivity(w) == 1 || !(w->pincaps & (1u << 4))) continue;
            if (pin_device(w) != order[pass]) continue;
            if (w->caps & (1u << 9)) continue;            /* digital (S/PDIF, HDMI) */
            int path[8], sel[8];
            int len = find_path(nid, W_DAC, 0, path, sel, 0);
            if (len <= 0) continue;
            setup_path(path, sel, len, 1);
            uint32_t ctl = 0x40;                          /* out enable */
            if (pin_device(w) == 2) ctl |= 0x80;          /* headphone amp */
            verb(nid, V_SET_PIN_CTL, ctl);
            if (w->pincaps & (1u << 16)) verb(nid, V_SET_EAPD, 0x02);
            int dac = path[len], known = 0;
            for (int i = 0; i < g_ndacs; i++) if (g_dacs[i] == dac) known = 1;
            if (!known && g_ndacs < 4) g_dacs[g_ndacs++] = dac;
            terminal_printf("[HDA] Output pin %d (%s) -> DAC %d\n", nid,
                            pin_device(w) == 1 ? "speaker" : pin_device(w) == 2 ? "headphones" : "line out", dac);
            routed++;
        }
    }
    return routed;
}

static int setup_input(void)
{
    int best = -1, best_score = -1;
    for (int nid = g_first; nid < g_first + g_count; nid++) {
        node_t *w = node(nid);
        if (!w || w->type != W_PIN || pin_connectivity(w) == 1 || !(w->pincaps & (1u << 5))) continue;
        int dev = pin_device(w);
        if (dev != 0xA && dev != 0x8) continue;           /* mic in, line in */
        int score = (dev == 0xA ? 2 : 0) + (pin_connectivity(w) == 2 ? 1 : 0);   /* built-in mic first */
        if (score > best_score) { best = nid; best_score = score; }
    }
    if (best < 0) return -1;
    for (int adc = g_first; adc < g_first + g_count; adc++) {
        node_t *a = node(adc);
        if (!a || a->type != W_ADC || (a->caps & (1u << 9))) continue;
        int path[8], sel[8];
        int len = find_path(adc, 0, best, path, sel, 0);
        if (len <= 0) continue;
        setup_path(path, sel, len, 0);
        node_t *p = node(best);
        uint32_t ctl = 0x20;                              /* in enable */
        uint32_t vref = p->pincaps >> 8 & 0xFF;
        if (vref & (1u << 2)) ctl |= 0x04;                /* 80% mic bias */
        else if (vref & (1u << 1)) ctl |= 0x01;           /* 50% */
        verb(best, V_SET_PIN_CTL, ctl);
        uint32_t c = amp_caps(best, 0);
        amp_on(best, 0, 0, (int)(c >> 8 & 0x7F) / 2);      /* mic boost: half way */
        g_adc = adc;
        g_in_ch = (a->caps & 1) ? 2 : 1;
        terminal_printf("[HDA] Microphone pin %d (%s) -> ADC %d\n", best,
                        pin_connectivity(p) == 2 ? "built-in" : "jack", adc);
        return 0;
    }
    return -1;
}

/* ==========================================================================
 * Streams
 * ========================================================================== */
static int stream_reset(int index)
{
    uint32_t o = sd(index);
    w8(o + SD_CTL, r8(o + SD_CTL) & (uint8_t)~2);           /* stop */
    w8(o + SD_CTL, r8(o + SD_CTL) | 1);
    if (wait_bits(o + SD_CTL, 8, 1, 1, 10000) != 0) return -1;
    w8(o + SD_CTL, r8(o + SD_CTL) & (uint8_t)~1);
    return wait_bits(o + SD_CTL, 8, 1, 0, 10000);
}

static void stream_setup(int index, int tag, uint64_t bdl_phys, uint32_t bytes, uint16_t fmt)
{
    uint32_t o = sd(index);
    stream_reset(index);
    w32(o + SD_CBL, bytes);
    w16(o + SD_LVI, PERIODS - 1);
    w16(o + SD_FMT, fmt);
    w32(o + SD_BDPL, (uint32_t)bdl_phys);
    w32(o + SD_BDPU, (uint32_t)(bdl_phys >> 32));
    w8(o + SD_CTL + 2, (uint8_t)(tag << 4));
    w8(o + SD_STS, 0x1C);
}

static void stream_run(int index, int on)
{
    uint32_t o = sd(index);
    uint8_t c = r8(o + SD_CTL);
    w8(o + SD_CTL, on ? (uint8_t)(c | 2) : (uint8_t)(c & ~2));
}

static int alloc_ring(bdl_t **bdl, uint64_t *bdl_phys, int16_t **ring, uint64_t *ring_phys, int ch)
{
    uint32_t bytes = RING_FR * (uint32_t)ch * 2;
    uint64_t pages = (bytes + 4095) / 4096;
    *bdl_phys = pmm_alloc_contiguous(1);
    *ring_phys = pmm_alloc_contiguous(pages);
    if (!*bdl_phys || !*ring_phys) return -1;
    *bdl = (bdl_t *)vmm_map_range(*bdl_phys, 4096, VMM_PROT_RW | VMM_PROT_NOCACHE);
    *ring = (int16_t *)vmm_map_range(*ring_phys, pages * 4096, VMM_PROT_RW | VMM_PROT_NOCACHE);
    if (!*bdl || !*ring) return -1;
    memset(*ring, 0, bytes);
    uint32_t per = bytes / PERIODS;
    for (int i = 0; i < PERIODS; i++) {
        (*bdl)[i].addr = *ring_phys + (uint64_t)i * per;
        (*bdl)[i].len = per;
        (*bdl)[i].ioc = 0;
    }
    return 0;
}

/* ==========================================================================
 * Playback: the output ring runs while something plays; the writer keeps
 * LEAD_FR frames queued ahead of the hardware.
 * ========================================================================== */
static int16_t *g_play;
static size_t g_play_len, g_play_pos;      /* 16 kHz frames */
static int g_play_sub;                     /* 0..2: which of the 3 48 kHz copies */
static int g_running;
static uint32_t g_fill;                    /* next ring frame to write */
static uint32_t g_hw_last;                 /* ring frame the hardware read last time */
static uint64_t g_hw_abs, g_end_abs, g_written_abs;
static int g_data_done;

static uint32_t out_hw_frame(void) { return (r32(sd(g_iss) + SD_LPIB) / (OUT_CH * 2)) % RING_FR; }

static void out_fill(void)
{
    uint32_t hw = out_hw_frame();
    g_hw_abs += (hw + RING_FR - g_hw_last) % RING_FR;
    g_hw_last = hw;
    uint32_t ahead = (g_fill + RING_FR - hw) % RING_FR;
    if (ahead > RING_FR - PERIOD_FR) ahead = 0;            /* the hardware overtook us: start again at it */
    if (!ahead) { g_fill = (hw + 480) % RING_FR; g_written_abs = g_hw_abs + 480; ahead = 480; }
    while (ahead < LEAD_FR) {
        int16_t s = 0;
        if (g_play_pos < g_play_len) {
            int16_t a = g_play[g_play_pos];
            int16_t b = g_play_pos + 1 < g_play_len ? g_play[g_play_pos + 1] : a;
            s = (int16_t)((a * (3 - g_play_sub) + b * g_play_sub) / 3);   /* x3, linear */
            s = (int16_t)(s * g_volume / 100);
            if (++g_play_sub == 3) { g_play_sub = 0; g_play_pos++; }
            if (g_play_pos >= g_play_len && !g_data_done) { g_data_done = 1; g_end_abs = g_written_abs + 1; }
        }
        out_ring[g_fill * 2] = s;
        out_ring[g_fill * 2 + 1] = s;
        g_fill = (g_fill + 1) % RING_FR;
        g_written_abs++;
        ahead++;
    }
}

int hda_play(const int16_t *pcm, size_t frames)
{
    if (!g_ok || !pcm || !frames) return -1;
    if (!g_play) g_play = (int16_t *)kmalloc_large(PLAY_MAX * sizeof(int16_t));
    if (!g_play) return -1;
    if (frames > PLAY_MAX) frames = PLAY_MAX;
    memcpy(g_play, pcm, frames * sizeof(int16_t));
    g_play_len = frames;
    g_play_pos = 0;
    g_play_sub = 0;
    g_data_done = 0;
    if (!g_running) {
        g_hw_last = out_hw_frame();
        g_hw_abs = 0;
        g_fill = (g_hw_last + 480) % RING_FR;
        g_written_abs = 480;
        out_fill();
        stream_run(g_iss, 1);
        g_running = 1;
    } else {
        out_fill();
    }
    return 0;
}

void hda_play_poll(void)
{
    if (!g_running) return;
    out_fill();
    if (g_data_done && g_hw_abs > g_end_abs + PERIOD_FR) {   /* all heard: stop and clear */
        stream_run(g_iss, 0);
        memset(out_ring, 0, RING_FR * OUT_CH * 2);
        g_running = 0;
    }
}

int hda_playing(void) { return g_running && !g_data_done; }

void hda_play_stop(void)
{
    if (!g_running) return;
    g_play_len = g_play_pos = 0;
    stream_run(g_iss, 0);
    memset(out_ring, 0, RING_FR * OUT_CH * 2);
    g_running = 0;
}

void hda_set_volume(int pct) { g_volume = pct < 0 ? 0 : pct > 100 ? 100 : pct; }

/* ==========================================================================
 * Capture: the input ring runs all the time; reads take what is new, at 16 kHz.
 * ========================================================================== */
static uint32_t g_in_rd;                   /* next ring frame to read */

static uint32_t in_hw_frame(void) { return (r32(sd(0) + SD_LPIB) / ((uint32_t)g_in_ch * 2)) % RING_FR; }

size_t hda_capture(int16_t *out, size_t max)
{
    if (!g_mic_ok) return 0;
    uint32_t hw = in_hw_frame();
    uint32_t avail = (hw + RING_FR - g_in_rd) % RING_FR;
    size_t n = 0;
    while (avail >= 3 && n < max) {
        int32_t sum = 0;
        for (int k = 0; k < 3; k++) {
            uint32_t f = (g_in_rd + (uint32_t)k) % RING_FR;
            sum += g_in_ch == 2 ? (in_ring[f * 2] + in_ring[f * 2 + 1]) / 2 : in_ring[f];
        }
        out[n++] = (int16_t)(sum / 3);
        g_in_rd = (g_in_rd + 3) % RING_FR;
        avail -= 3;
    }
    return n;
}

void hda_flush_input(void) { if (g_mic_ok) g_in_rd = in_hw_frame(); }

int hda_mic_ready(void) { return g_mic_ok; }

/* ==========================================================================
 * Bring-up
 * ========================================================================== */
static int rings_start(void)
{
    w8(CORBCTL, 0);
    w8(RIRBCTL, 0);
    wait_bits(CORBCTL, 8, 2, 0, 1000);
    wait_bits(RIRBCTL, 8, 2, 0, 1000);
    uint64_t page = pmm_alloc_contiguous(1);
    if (!page) return -1;
    uint8_t *v = (uint8_t *)vmm_map_range(page, 4096, VMM_PROT_RW | VMM_PROT_NOCACHE);
    if (!v) return -1;
    memset(v, 0, 4096);
    corb = (uint32_t *)v;                         /* 256 x 4 bytes */
    rirb = (uint32_t *)(v + 2048);                /* 256 x 8 bytes */
    corb_phys = page;
    rirb_phys = page + 2048;
    if (r8(CORBSIZE) & 0x40) w8(CORBSIZE, 2);
    if (r8(RIRBSIZE) & 0x40) w8(RIRBSIZE, 2);
    w32(CORBLBASE, (uint32_t)corb_phys);
    w32(CORBUBASE, (uint32_t)(corb_phys >> 32));
    w16(CORBRP, 0x8000);                           /* reset the read pointer */
    wait_bits(CORBRP, 16, 0x8000, 0x8000, 1000);
    w16(CORBRP, 0);
    wait_bits(CORBRP, 16, 0x8000, 0, 1000);
    w16(CORBWP, 0);
    w32(RIRBLBASE, (uint32_t)rirb_phys);
    w32(RIRBUBASE, (uint32_t)(rirb_phys >> 32));
    w16(RIRBWP, 0x8000);
    w16(RINTCNT, 0xFF);                             /* QEMU pauses the CORB after RINTCNT replies */
    rirb_rp = 0;
    w8(CORBCTL, 2);
    w8(RIRBCTL, 2);
    return 0;
}

int hda_init(pci_device_t *dev)
{
    uint64_t bar = dev->bar[0] & ~0xFULL;
    if ((dev->bar[0] & 6) == 4) bar |= (uint64_t)dev->bar[1] << 32;     /* 64-bit BAR */
    if (!bar) return -1;
    mmio = (volatile uint8_t *)vmm_map_range(bar, 0x4000, VMM_PROT_RW | VMM_PROT_NOCACHE);
    if (!mmio) return -1;
    terminal_printf("[HDA] Controller %04x:%04x at 0x%llx\n", dev->vendor_id, dev->device_id, (unsigned long long)bar);

    /* reset */
    w32(INTCTL, 0);
    w32(GCTL, r32(GCTL) & ~1u);
    if (wait_bits(GCTL, 32, 1, 0, 100000) != 0) { terminal_puts("[HDA] Controller did not enter reset\n"); return -1; }
    udelay(100);
    w32(GCTL, r32(GCTL) | 1u);
    if (wait_bits(GCTL, 32, 1, 1, 100000) != 0) { terminal_puts("[HDA] Controller did not leave reset\n"); return -1; }
    udelay(1000);                                   /* codecs announce themselves */
    uint16_t codecs = r16(STATESTS);
    w16(STATESTS, codecs);
    uint16_t gcap = r16(GCAP);
    g_iss = gcap >> 8 & 0xF;
    g_oss = gcap >> 12 & 0xF;
    if (!codecs || !g_oss) { terminal_printf("[HDA] No codec (status 0x%x) or output stream\n", codecs); return -1; }
    if (rings_start() != 0) return -1;

    /* the first codec that has analog outputs */
    int found = -1;
    for (int cad = 0; cad < 15 && found < 0; cad++) {
        if (!(codecs & (1u << cad))) continue;
        g_cad = cad;
        uint32_t vid = param(0, 0x00);
        if (vid == 0xFFFFFFFFu && !g_single_cmd) {     /* command rings silent: immediate commands */
            g_single_cmd = 1;
            vid = param(0, 0x00);
        }
        if (vid == 0xFFFFFFFFu) { terminal_printf("[HDA] Codec %d does not answer\n", cad); continue; }
        if (scan_codec() != 0) { terminal_printf("[HDA] Codec %d (%x): no audio function group\n", cad, vid); continue; }
        terminal_printf("[HDA] Codec %d: %x, nodes %d..%d\n", cad, vid, g_first, g_first + g_count - 1);
        if (setup_outputs() > 0) found = cad;
        else terminal_printf("[HDA] Codec %d: no speaker, headphone or line-out path\n", cad);
    }
    g_cad = found;
    if (g_cad < 0) { terminal_puts("[HDA] No codec with a usable speaker or headphone output\n"); return -1; }

    if (alloc_ring(&out_bdl, &out_bdl_phys, &out_ring, &out_ring_phys, OUT_CH) != 0) return -1;
    uint16_t fmt_out = 0x0010 | (OUT_CH - 1);            /* 48 kHz, 16-bit */
    stream_setup(g_iss, 1, out_bdl_phys, RING_FR * OUT_CH * 2, fmt_out);
    for (int i = 0; i < g_ndacs; i++) {
        verb(g_dacs[i], 0x2, fmt_out);
        verb(g_dacs[i], V_SET_STREAM, 1 << 4);
    }
    g_ok = 1;

    if (g_iss > 0 && setup_input() == 0 &&
        alloc_ring(&in_bdl, &in_bdl_phys, &in_ring, &in_ring_phys, g_in_ch) == 0) {
        uint16_t fmt_in = (uint16_t)(0x0010 | (g_in_ch - 1));
        verb(g_adc, 0x2, fmt_in);
        verb(g_adc, V_SET_STREAM, 2 << 4);
        stream_setup(0, 2, in_bdl_phys, RING_FR * (uint32_t)g_in_ch * 2, fmt_in);
        stream_run(0, 1);
        g_in_rd = 0;
        g_mic_ok = 1;
    }
    terminal_printf("[HDA] Ready: speaker output%s (%s commands)\n", g_mic_ok ? " and microphone" : ", no microphone",
                    g_single_cmd ? "immediate" : "CORB/RIRB");
    return 0;
}

int hda_ready(void) { return g_ok; }

/* For Device Manager / tests: how far the streams have run. */
void hda_debug(char *out, size_t n)
{
    if (!g_ok) { snprintf(out, n, "HDA not active"); return; }
    snprintf(out, n, "out lpib %u running %d, in lpib %u, codec %d", (unsigned)r32(sd(g_iss) + SD_LPIB), g_running,
             g_mic_ok ? (unsigned)r32(sd(0) + SD_LPIB) : 0u, g_cad);
}
