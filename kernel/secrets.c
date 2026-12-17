/*
 * JARVIS AI OS — per-account secrets (kernel/secrets.c)
 *
 * API keys for the online model (and later the online speech services) live
 * here: one encrypted file per account, never in the settings registry, so
 * they do not show up in Registry Editor, `settings` listings or exports.
 *
 *   /kryzen/system/machine.key     32 random bytes, made on first use
 *   /kryzen/system/secrets-<uid>   "KSEC1" | iv[12] | tag[16] | AES-256-GCM(text)
 *
 * The file key is HKDF-SHA256(machine key, "uid=<uid>"), so a copied secrets
 * file is useless on another PC or under another account. Honest limit: the
 * disk itself is not encrypted yet, so someone with the whole disk (machine
 * key included) can recover the keys.
 *
 * Text inside: one "name=value" line per secret.
 */
#include "kernel.h"
#include "crypto.h"
#include <string.h>
#include <stdio.h>

#define MACHINE_KEY_FILE "/kryzen/system/machine.key"
#define SECRETS_MAGIC    "KSEC1"
#define SECRETS_MAX      4096

static uint8_t g_machine[32];
static int g_machine_ok;

static int machine_key(void)
{
    if (g_machine_ok) return 0;
    char buf[64];
    int n = vfs_read_file(MACHINE_KEY_FILE, buf, sizeof(buf));
    if (n == 32) {
        memcpy(g_machine, buf, 32);
        g_machine_ok = 1;
        return 0;
    }
    crypto_random(g_machine, sizeof(g_machine));
    vfs_mkdir("/kryzen/system");
    if (vfs_write_file(MACHINE_KEY_FILE, g_machine, sizeof(g_machine)) != 0) return -1;
    g_machine_ok = 1;
    return 0;
}

static void file_key(int uid, uint8_t out[32])
{
    static const char salt[] = "kryzen-secrets-v1";
    uint8_t prk[32];
    char info[32];
    int il = snprintf(info, sizeof(info), "uid=%d", uid);
    hkdf_extract(HASH_SHA256, (const uint8_t *)salt, sizeof(salt) - 1, g_machine, sizeof(g_machine), prk);
    hkdf_expand(HASH_SHA256, prk, (const uint8_t *)info, (size_t)il, out, 32);
    memset(prk, 0, sizeof(prk));
}

static void secrets_path(int uid, char *out, size_t n)
{
    snprintf(out, n, "/kryzen/system/secrets-%d", uid);
}

/* The decrypted text of `uid`'s secrets ("" if none). 0, or -1 if the file
 * is damaged or was made on another PC. */
static int load(int uid, char *text, size_t n)
{
    static char raw[SECRETS_MAX + 64];
    char path[64];
    text[0] = 0;
    if (uid <= 0 || machine_key() != 0) return -1;
    secrets_path(uid, path, sizeof(path));
    int len = vfs_read_file(path, raw, sizeof(raw));
    if (len <= 0) return 0;                                 /* nothing saved yet */
    if (len < 33 || memcmp(raw, SECRETS_MAGIC, 5) || (size_t)(len - 33) >= n) return -1;
    uint8_t key[32];
    aes_ctx_t aes;
    file_key(uid, key);
    aes_setkey(&aes, key, 256);
    int rc = aes_gcm_decrypt(&aes, (uint8_t *)raw + 5, (const uint8_t *)path, strlen(path),
                             (uint8_t *)raw + 33, (size_t)(len - 33), (uint8_t *)text, (uint8_t *)raw + 17);
    memset(key, 0, sizeof(key));
    memset(&aes, 0, sizeof(aes));
    if (rc != 0) { text[0] = 0; return -1; }
    text[len - 33] = 0;
    return 0;
}

static int save(int uid, const char *text)
{
    static char raw[SECRETS_MAX + 64];
    char path[64];
    size_t tl = strlen(text);
    if (uid <= 0 || tl >= SECRETS_MAX || machine_key() != 0) return -1;
    secrets_path(uid, path, sizeof(path));
    if (!tl) return vfs_delete(path) == 0 || vfs_read_file(path, raw, 1) <= 0 ? 0 : -1;
    uint8_t key[32];
    aes_ctx_t aes;
    file_key(uid, key);
    aes_setkey(&aes, key, 256);
    memcpy(raw, SECRETS_MAGIC, 5);
    crypto_random(raw + 5, 12);
    aes_gcm_encrypt(&aes, (uint8_t *)raw + 5, (const uint8_t *)path, strlen(path),
                    (const uint8_t *)text, tl, (uint8_t *)raw + 33, (uint8_t *)raw + 17);
    memset(key, 0, sizeof(key));
    memset(&aes, 0, sizeof(aes));
    vfs_mkdir("/kryzen/system");
    int rc = vfs_write_file(path, raw, 33 + tl);
    memset(raw, 0, sizeof(raw));
    return rc;
}

int secret_get(const char *name, char *out, size_t n)
{
    static char text[SECRETS_MAX];
    if (n) out[0] = 0;
    if (load(user_uid(), text, sizeof(text)) != 0) return -1;
    size_t nl = strlen(name);
    for (char *line = text; *line; ) {
        char *end = strchr(line, '\n');
        size_t ll = end ? (size_t)(end - line) : strlen(line);
        if (ll > nl && !strncmp(line, name, nl) && line[nl] == '=') {
            size_t vl = ll - nl - 1;
            if (vl >= n) vl = n - 1;
            memcpy(out, line + nl + 1, vl);
            out[vl] = 0;
            memset(text, 0, sizeof(text));
            return 0;
        }
        line += ll + (end ? 1 : 0);
    }
    memset(text, 0, sizeof(text));
    return -1;
}

int secret_set(const char *name, const char *value)
{
    static char text[SECRETS_MAX], out[SECRETS_MAX];
    int uid = user_uid();
    if (!name[0] || strchr(name, '=') || strchr(name, '\n') || strchr(value, '\n')) return -1;
    if (load(uid, text, sizeof(text)) != 0) text[0] = 0;   /* damaged: start again */
    size_t nl = strlen(name), on = 0;
    out[0] = 0;
    for (char *line = text; *line; ) {                      /* every other secret, kept */
        char *end = strchr(line, '\n');
        size_t ll = end ? (size_t)(end - line) : strlen(line);
        if (!(ll > nl && !strncmp(line, name, nl) && line[nl] == '=') && ll && on + ll + 2 < sizeof(out)) {
            memcpy(out + on, line, ll);
            on += ll;
            out[on++] = '\n';
        }
        line += ll + (end ? 1 : 0);
    }
    if (value[0]) {
        int w = snprintf(out + on, sizeof(out) - on, "%s=%s\n", name, value);
        if (w < 0 || on + (size_t)w >= sizeof(out)) { memset(text, 0, sizeof(text)); return -1; }
        on += (size_t)w;
    }
    out[on] = 0;
    int rc = save(uid, out);
    memset(text, 0, sizeof(text));
    memset(out, 0, sizeof(out));
    return rc;
}

int secret_has(const char *name)
{
    char v[8];
    int ok = secret_get(name, v, sizeof(v)) == 0 && v[0];
    memset(v, 0, sizeof(v));
    return ok;
}

/* Paths the AI's tools must never read, copy or show: their contents would
 * go to the online provider with the tool result. */
int secret_path_blocked(const char *text)
{
    return text && (strstr(text, "machine.key") || strstr(text, "secrets-"));
}

/* Names of the signed-in account's secrets (Control Panel > Credential
 * Manager lists them; values never leave this file). Returns how many. */
int secret_names(char names[][48], int max)
{
    static char text[SECRETS_MAX];
    int n = 0;
    if (load(user_uid(), text, sizeof(text)) != 0) { memset(text, 0, sizeof(text)); return -1; }
    for (char *line = text; *line && n < max; ) {
        char *end = strchr(line, '\n');
        size_t ll = end ? (size_t)(end - line) : strlen(line);
        char *eq = memchr(line, '=', ll);
        if (eq && eq > line) {
            size_t nl = (size_t)(eq - line);
            if (nl >= 48) nl = 47;
            memcpy(names[n], line, nl);
            names[n][nl] = 0;
            n++;
        }
        line += ll + (end ? 1 : 0);
    }
    memset(text, 0, sizeof(text));
    return n;
}
