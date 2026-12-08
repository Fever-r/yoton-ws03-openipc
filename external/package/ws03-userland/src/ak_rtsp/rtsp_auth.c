#define _GNU_SOURCE
#include "rtsp_auth.h"
#include <crypt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int b64(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

/* Require canonical RFC 4648 padding; reject embedded NULs before crypt. */
static bool decode(const char *src, size_t len, char *out, size_t cap)
{
    size_t used = 0;
    if (!len || len % 4) return false;
    for (size_t i = 0; i < len; i += 4) {
        int a = b64(src[i]), b = b64(src[i+1]);
        int c = b64(src[i+2]), d = b64(src[i+3]);
        unsigned char octets[3];
        size_t n = 1;
        if (a < 0 || b < 0) return false;
        octets[0] = (a << 2) | (b >> 4);
        if (src[i+2] == '=') {
            if (i + 4 != len || src[i+3] != '=' || (b & 15)) return false;
        } else {
            if (c < 0) return false;
            octets[n++] = (b << 4) | (c >> 2);
            if (src[i+3] == '=') {
                if (i + 4 != len || (c & 3)) return false;
            } else {
                if (d < 0) return false;
                octets[n++] = (c << 6) | d;
            }
        }
        if (n >= cap - used || memchr(octets, '\0', n)) return false;
        memcpy(out + used, octets, n);
        used += n;
    }
    out[used] = '\0';
    return true;
}

unsigned rtsp_auth_crypt_calls;

static bool ct_equal(const char *a, size_t na, const char *b, size_t nb)
{
    volatile unsigned diff = na != nb;
    size_t n = na < nb ? na : nb;
    for (size_t i = 0; i < n; i++)
        diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return diff == 0;
}

/* root's crypt hash from shadow; 0 when missing, empty, locked or unreadable. */
static size_t root_hash(const char *shadow, char *out, size_t cap)
{
    char line[512];
    size_t n = 0;
    FILE *f = fopen(shadow, "re");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strchr(line, '\n')) break;
        if (strncmp(line, "root:", 5)) continue;
        char *hash = line + 5;
        char *end = strchr(hash, ':');
        if (!end || end == hash || *hash == '!' || *hash == '*') break;
        n = (size_t)(end - hash);
        if (n >= cap) { n = 0; break; }
        memcpy(out, hash, n);
        out[n] = '\0';
        break;
    }
    fclose(f);
    return n;
}

static bool hash_matches(const char *hash, const char *password)
{
    /* crypt_r is crypt() with per-call state; RTSP clients run in different threads. */
    struct crypt_data data = {0};
    if (!*password) return false;
    __atomic_add_fetch(&rtsp_auth_crypt_calls, 1, __ATOMIC_RELAXED);
    const char *actual = crypt_r(password, hash, &data);
    return actual && ct_equal(actual, strlen(actual), hash, strlen(hash));
}

bool ws03_password_matches(const char *shadow, const char *password)
{
    char hash[256];
    return root_hash(shadow, hash, sizeof(hash)) && hash_matches(hash, password);
}

/* SHA-512 crypt costs ~200 ms per call on the ARM926, and every DESCRIBE, SETUP
 * and PLAY carries the header, so a session start used to spend ~1 s in crypt.
 * Remember the one credential that last verified, together with the shadow hash
 * it verified against.  Shadow is still read on every request: a new password or
 * a locked/emptied account misses the cache (or fails before it) at once. */
static pthread_mutex_t g_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_cache_hash[256];
static char g_cache_cred[192];
static size_t g_cache_cred_len;

bool rtsp_auth_allowed(bool enabled, const char *shadow, const char *header, size_t len)
{
    char decoded[256], hash[256];
    bool ok, hit;
    if (!enabled) return true;
    if (!header || len < 7 || strncasecmp(header, "Basic", 5) ||
        (header[5] != ' ' && header[5] != '\t'))
        return false;
    header += 6;
    len -= 6;
    while (len && (*header == ' ' || *header == '\t')) { header++; len--; }
    while (len && (header[len-1] == ' ' || header[len-1] == '\t')) len--;
    if (!len || len >= sizeof(g_cache_cred)) return false;
    size_t hlen = root_hash(shadow, hash, sizeof(hash));
    if (!hlen) return false;

    pthread_mutex_lock(&g_cache_lock);
    hit = g_cache_cred_len &&
        ct_equal(g_cache_hash, strlen(g_cache_hash), hash, hlen) &&
        ct_equal(g_cache_cred, g_cache_cred_len, header, len);
    pthread_mutex_unlock(&g_cache_lock);
    if (hit) return true;

    ok = decode(header, len, decoded, sizeof(decoded)) &&
        !strncmp(decoded, "root:", 5) && hash_matches(hash, decoded + 5);
    memset(decoded, 0, sizeof(decoded));
    __asm__ __volatile__("" : : "r"(decoded) : "memory");
    if (ok) {
        pthread_mutex_lock(&g_cache_lock);
        memcpy(g_cache_hash, hash, hlen + 1);
        memcpy(g_cache_cred, header, len);
        g_cache_cred_len = len;
        pthread_mutex_unlock(&g_cache_lock);
    }
    return ok;
}

bool rtsp_auth_config(const char *path)
{
    char *line = NULL;
    size_t cap = 0;
    bool enabled = true;
    FILE *f = fopen(path, "re");
    if (!f) return true;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        if (n && line[n-1] == '\n') line[--n] = '\0';
        if (n && line[n-1] == '\r') line[--n] = '\0';
        if (n >= 10 && !strncmp(line, "rtsp.auth=", 10))
            enabled = n != 13 || memcmp(line + 10, "off", 3) != 0;
    }
    if (ferror(f)) enabled = true;
    free(line);
    fclose(f);
    return enabled;
}
