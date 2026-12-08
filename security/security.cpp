/*
 * =============================================================================
 * JARVIS AI OS — Security Daemon  (security/security.cpp)
 * Language: C++20
 *
 * Security subsystems:
 *   1. Syscall auditor    — hooks every syscall, scores sequences for anomalies
 *   2. Network monitor    — per-packet header analysis
 *   3. Disk encryption    — AES-256-XTS on all non-/boot partitions
 *   4. Biometric auth     — voiceprint + optional face model
 *   5. Anomaly AI         — ML model scores behaviour streams
 *
 * [MODEL_SLOT:SECURITY_ANOMALY]
 *   Lightweight anomaly detection model.
 *   Options (from HuggingFace):
 *     - Autoencoder trained on benign syscall N-grams (custom train)
 *     - DistilBERT fine-tuned on ADFA-LD syscall dataset
 *     - IsolationForest (scikit-learn → ONNX export)
 *   Place ONNX model at: /kryzen/models/security/anomaly.onnx
 *   Training data: ADFA-LD, UNSW-NB15, or custom recording from your system
 *
 * [MODEL_SLOT:VOICE_AUTH]
 *   Speaker verification model for authentication.
 *   Options:
 *     - SpeechBrain ECAPA-TDNN: speechbrain/spkrec-ecapa-voxceleb
 *     - Resemblyzer (cosine similarity on d-vectors)
 *   Place model at: /kryzen/models/security/speaker_verify.onnx
 *
 * [MODEL_SLOT:FACE_AUTH] (optional, requires camera)
 *   - Arcface (Insightface): /kryzen/models/security/arcface.onnx
 *   - HuggingFace: deepinsight/insightface
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include <cstring>
#include <cstdint>
#include <cstdio>

/* ============================================================================
 * Syscall sequence ring buffer
 * We record the last N syscall numbers to detect suspicious patterns.
 * ============================================================================ */
static constexpr size_t SYSCALL_HISTORY = 64;

static uint64_t syscall_history[SYSCALL_HISTORY] = {};
static size_t   syscall_head = 0;

/* Syscall categories for quick pre-filtering */
enum class SyscallCategory {
    NORMAL,
    SENSITIVE,   /* file write, network, exec */
    DANGEROUS,   /* ptrace, mount, mknod, setuid */
};

static SyscallCategory categorize_syscall(uint64_t nr)
{
    /* Linux x86_64 syscall numbers */
    switch (nr) {
    /* Dangerous: privilege escalation, kernel manipulation */
    case 101: /* ptrace   */
    case 165: /* mount    */
    case 133: /* mknod    */
    case 105: /* setuid   */
    case 117: /* setresuid*/
    case 317: /* seccomp  */
        return SyscallCategory::DANGEROUS;

    /* Sensitive: IO, networking, execution */
    case 2:   /* open     */
    case 56:  /* clone    */
    case 57:  /* fork     */
    case 59:  /* execve   */
    case 41:  /* socket   */
    case 42:  /* connect  */
    case 44:  /* sendto   */
    case 1:   /* write    */
    case 87:  /* unlink   */
        return SyscallCategory::SENSITIVE;

    default:
        return SyscallCategory::NORMAL;
    }
}

/* ============================================================================
 * Anomaly Detector
 * [MODEL_SLOT:SECURITY_ANOMALY]
 * ============================================================================ */
/* Deterministic, no model needed. An ONNX anomaly model can score the same
 * ring later ([MODEL_SLOT:SECURITY_ANOMALY]); until one is linked this is
 * what actually runs, and it says so rather than reporting a model it has
 * not loaded.
 *
 * It counts how much of the recent window is privileged work instead of
 * firing on a single call. The old version returned 0.95 whenever ptrace
 * appeared anywhere in the 64-entry ring, so ONE ptrace kept every later
 * syscall over the alert threshold until it aged out — up to 64 identical
 * alerts, each one spoken aloud by the daemon. */
class AnomalyDetector {
public:
    bool init(const char *model_path)
    {
        if (vfs_size(model_path) > 0)
            terminal_printf("[SEC] Anomaly model found at %s (ONNX not linked; using the built-in rules)\n",
                            model_path);
        else
            terminal_puts("[SEC] Anomaly detection: built-in syscall rules (no model in this build)\n");
        loaded_ = true;
        return true;
    }

    /* Returns anomaly score 0.0–1.0 over the window. */
    float score(const uint64_t *syscall_seq, size_t len)
    {
        if (!loaded_ || !len) return 0.0f;

        size_t dangerous = 0, sensitive = 0, used = 0;
        for (size_t i = 0; i < len; i++) {
            if (syscall_seq[i] == 0 && i) continue;          /* ring not full yet */
            used++;
            switch (categorize_syscall(syscall_seq[i])) {
            case SyscallCategory::DANGEROUS: dangerous++; break;
            case SyscallCategory::SENSITIVE: sensitive++; break;
            default: break;
            }
        }
        if (used < 8) return 0.0f;                           /* too little to judge */

        /* Privileged calls are normal in ones and twos (a package installing,
         * a service dropping privileges). A window that is mostly privileged
         * work is not. */
        float d = (float)dangerous / (float)used;
        float sc = d * 1.6f + ((float)sensitive / (float)used) * 0.25f;
        if (dangerous < 3) sc *= 0.35f;                      /* isolated calls stay quiet */
        return sc > 1.0f ? 1.0f : sc;
    }

private:
    bool loaded_ = false;
};

/* ============================================================================
 * Voice Authenticator
 * [MODEL_SLOT:VOICE_AUTH]
 * ============================================================================ */
class VoiceAuthenticator {
public:
    bool init(const char *model_path)
    {
        model_available_ = vfs_size(model_path) > 0;
        loaded_ = true;
        terminal_printf("[SEC] Speaker verification: %s\n", model_available_
            ? "model found but ONNX is not linked; voiceprint checks stay off"
            : "no model in this build; voiceprint checks are off");
        return true;
    }

    /* Enrol: store user voiceprint embedding */
    bool enrol(const int16_t *pcm, size_t frames)
    {
        if (!loaded_) return false;
        /*
         * Real implementation:
         *   1. Compute d-vector / x-vector via ECAPA-TDNN
         *   2. Store embedding in encrypted keystore
         *   3. Return true on success
         */
        (void)pcm; (void)frames;
        if (!model_available_) return false;     /* nothing to compute an embedding with */
        enrolled_ = true;
        return true;
    }

    /* Verify: compare new speech against the stored voiceprint.
     *
     * There is no speaker-verification model in this build, so this cannot
     * tell one speaker from another and MUST NOT say yes. It used to return
     * true unconditionally (marked "stub: always pass"), which would have
     * accepted any voice the moment anything called it — it is not wired to
     * sign-in
     * today, but left like that it was one call site away from being an
     * authentication bypass. Spoken sign-in is handled by the passphrase
     * match in kernel/accounts.c instead. */
    bool verify(const int16_t *pcm, size_t frames, float threshold = 0.85f)
    {
        (void)pcm; (void)frames; (void)threshold;
        if (!model_available_) return false;        /* fail closed, always */
        return false;
    }

    bool can_verify() const { return model_available_; }

private:
    bool loaded_   = false;
    bool enrolled_ = false;
    bool model_available_ = false;
    float enrolled_embedding_[256] = {}; /* d-vector dimension */
};

/* ============================================================================
 * Disk Encryption
 * Not implemented. disk_encryption_init() below says so at boot. The stub
 * key buffer and derive_disk_key() that used to sit here were never called
 * (two build warnings) and only described a KDF that does not exist; a real
 * one needs an encrypting block layer under KryzenFS plus a key from the
 * passphrase and the TPM.
 * ============================================================================ */

/* ============================================================================
 * Network Packet Monitor
 * Called from NIC driver for every received packet header.
 * ============================================================================ */
struct IpHeader {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t flags_frag;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
};

static uint32_t blocked_ips[1024] = {};
static int      blocked_count     = 0;

static bool is_blocked(uint32_t ip)
{
    for (int i = 0; i < blocked_count; i++)
        if (blocked_ips[i] == ip) return true;
    return false;
}

extern "C" void security_net_audit(const uint8_t *pkt_hdr, size_t len)
{
    if (len < sizeof(IpHeader)) return;
    const IpHeader *ip = reinterpret_cast<const IpHeader *>(pkt_hdr);

    /* Block known-bad IPs */
    if (is_blocked(ip->src_ip)) {
        /* Drop packet at driver level (return without processing) */
        terminal_printf("[SEC] Blocked packet from IP: %u.%u.%u.%u\n",
            (ip->src_ip >> 24) & 0xFF,
            (ip->src_ip >> 16) & 0xFF,
            (ip->src_ip >>  8) & 0xFF,
            (ip->src_ip      ) & 0xFF);
        return;
    }

    /* Anomalous protocol check */
    if (ip->protocol == 255) { /* reserved — often used in probes */
        ipc_message_t alert{};
        alert.type = IPC_SECURITY_ALERT;
        const char *msg = "Suspicious network protocol detected";
        strncpy((char *)alert.payload, msg, sizeof(alert.payload)-1);
        ipc_send(&alert);
    }
}

/* ============================================================================
 * Syscall Auditor (called from kernel for every syscall)
 * ============================================================================ */
static AnomalyDetector g_anomaly;
static VoiceAuthenticator g_voice_auth;
static constexpr float ALERT_THRESHOLD = 0.80f;

/* Alerts are rate limited. Every syscall in the system passes through here,
 * and the payload is spoken aloud and appended to the audit log by the
 * daemon, so an unthrottled alert is a denial of service that any program
 * can trigger from user space just by calling mount() in a loop. What is
 * suppressed is counted, not lost: the next alert carries the count. */
#define ALERT_COOLDOWN_TICKS  (100 * 30)        /* 30 s between alerts */
#define LOG_COOLDOWN_TICKS    (100 * 2)         /* 2 s between console lines */

static uint64_t g_last_alert_tick;
static uint64_t g_last_log_tick;
static uint32_t g_alerts_suppressed;
static uint32_t g_dangerous_seen;

static void raise_alert(const char *what, float score)
{
    uint64_t now = g_kstate.uptime_ticks;
    if (g_last_alert_tick && now - g_last_alert_tick < ALERT_COOLDOWN_TICKS) {
        g_alerts_suppressed++;
        return;
    }
    g_last_alert_tick = now;

    ipc_message_t alert{};
    alert.type = IPC_SECURITY_ALERT;
    char msg[256];
    /* Say what was seen and nothing more. The old text claimed "Process
     * suspended." and "Locking session." — neither of which this code does. */
    if (g_alerts_suppressed)
        snprintf(msg, sizeof(msg),
                 "Unusual system activity: %s, score %.2f. %u more since the last warning.",
                 what, (double)score, g_alerts_suppressed);
    else
        snprintf(msg, sizeof(msg), "Unusual system activity: %s, score %.2f.",
                 what, (double)score);
    g_alerts_suppressed = 0;
    strncpy((char *)alert.payload, msg, sizeof(alert.payload) - 1);
    alert.payload[sizeof(alert.payload) - 1] = 0;
    alert.payload_len = strlen((const char *)alert.payload);
    ipc_send(&alert);
}

extern "C" void security_audit(uint64_t syscall_nr, uint64_t *args)
{
    (void)args;

    /* Record in ring buffer */
    syscall_history[syscall_head % SYSCALL_HISTORY] = syscall_nr;
    syscall_head++;

    SyscallCategory cat = categorize_syscall(syscall_nr);
    if (cat == SyscallCategory::DANGEROUS) {
        g_dangerous_seen++;
        uint64_t now = g_kstate.uptime_ticks;
        if (!g_last_log_tick || now - g_last_log_tick >= LOG_COOLDOWN_TICKS) {
            terminal_printf("[SEC] Privileged syscall %llu (%u so far)\n",
                            syscall_nr, g_dangerous_seen);
            g_last_log_tick = now;
        }
        float score = g_anomaly.score(syscall_history, SYSCALL_HISTORY);
        if (score > ALERT_THRESHOLD) raise_alert("privileged system calls", score);
    }

    /* Periodic look at the whole window */
    if ((syscall_head & 0xFF) == 0) {
        float score = g_anomaly.score(syscall_history, SYSCALL_HISTORY);
        if (score > ALERT_THRESHOLD) raise_alert("a run of privileged system calls", score);
    }
}

/* ============================================================================
 * Security daemon thread
 * ============================================================================ */
extern "C" void security_daemon_thread(void)
{
    g_anomaly.init("/kryzen/models/security/anomaly.onnx");
    g_voice_auth.init("/kryzen/models/security/speaker_verify.onnx");

    terminal_puts("[SEC] Security daemon running\n");

    vfs_mkdir("/kryzen/logs");          /* the log is written below; make sure it has a home */

    for (;;) {
        while (ipc_has_message(IPC_SECURITY_ALERT)) {
            ipc_message_t alert = ipc_recv_next();
            tts_speak((const char *)alert.payload, alert.payload_len);
            /* Plain text, not encrypted: the disk is not encrypted either
             * (see disk_encryption_init), so do not imply that it is. */
            vfs_append("/kryzen/logs/security.log",
                       (const char *)alert.payload, alert.payload_len);
            vfs_append("/kryzen/logs/security.log", "\n", 1);
        }
        /* Sleep rather than spin: this used to be a bare cpu_relax() loop,
         * which kept a core busy for the whole uptime. */
        kthread_sleep(25);              /* 250 ms */
    }
}

/* ============================================================================
 * C interface
 * ============================================================================ */
extern "C" {

void security_respond(void *msg_void)
{
    ipc_message_t *msg = (ipc_message_t *)msg_void;
    tts_speak((const char *)msg->payload, msg->payload_len);
}

void disk_encryption_init(void)
{
    /* Not implemented: the disk is not encrypted. Say so plainly, so no one
     * relies on protection that is not there. (Planned: key from the
     * passphrase + TPM, an encrypting block layer under KryzenFS.) */
    terminal_puts("[SEC] Disk encryption: not available yet; files on the disk are stored unencrypted\n");
}

} /* extern "C" */
