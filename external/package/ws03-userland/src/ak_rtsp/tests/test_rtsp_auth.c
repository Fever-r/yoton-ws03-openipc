#define _GNU_SOURCE
#include "../rtsp_auth.h"
#include <crypt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned passed, failed;
#define check(name, condition) do { \
    if (condition) { puts("PASS " name); passed++; } \
    else { puts("FAIL " name); failed++; } \
} while (0)

static void fixture(const char *file, const char *value)
{
    FILE *f = fopen(file, "w");
    if (!f || fputs(value, f) == EOF || fclose(f)) exit(2);
}

static void shadow(const char *file, const char *hash)
{
    char line[384];
    snprintf(line, sizeof(line), "daemon:*:0:0:0::::\nroot:%s:0:0:99999:7:::\n", hash);
    fixture(file, line);
}

static bool auth(const char *file, const char *header)
{
    return rtsp_auth_allowed(true, file, header, header ? strlen(header) : 0);
}

int main(void)
{
    const char *tmpdir = getenv("TMPDIR");
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/ws03-rtsp-auth.XXXXXX",
                     tmpdir && *tmpdir ? tmpdir : "/tmp");
    if (n < 0 || (size_t)n >= sizeof(path)) return 2;
    int fd = mkstemp(path);
    if (fd < 0) return 2;
    close(fd);
    const char *good = "Basic cm9vdDpmaXh0dXJlOnBhc3M="; /* root:fixture:pass */
    struct crypt_data data = {0};
    const char *hash = crypt_r("fixture:pass", "$6$test-salt$", &data);
    if (!hash || strncmp(hash, "$6$", 3)) { unlink(path); return 2; }
    shadow(path, hash);
    check("valid canonical Basic, password contains colon", auth(path, good));
    check("scheme case and whitespace", auth(path, "bAsIc\t cm9vdDpmaXh0dXJlOnBhc3M=\t"));
    unsigned before = rtsp_auth_crypt_calls;
    check("repeated valid credential uses the cache (no crypt)",
          auth(path, good) && auth(path, good) && rtsp_auth_crypt_calls == before);
    check("wrong password still fails after a cached success", !auth(path, "Basic cm9vdDp3cm9uZw=="));
    check("wrong password ran crypt (no cache shortcut on failure)", rtsp_auth_crypt_calls == before + 1);
    check("missing header denied", !auth(path, NULL));
    check("wrong scheme denied", !auth(path, "Digest cm9vdDpmaXh0dXJlOnBhc3M="));
    check("wrong username denied", !auth(path, "Basic dXNlcjpmaXh0dXJlOnBhc3M="));
    check("wrong password denied", !auth(path, "Basic cm9vdDp3cm9uZw=="));
    check("blank password denied", !auth(path, "Basic cm9vdDo="));
    check("invalid Base64 alphabet denied", !auth(path, "Basic cm9vdDpmaXh0dXJlOnBhc3M?"));
    check("noncanonical padding denied", !auth(path, "Basic cm9vdDpmaXh0dXJlOnBhc3N="));
    check("embedded NUL denied", !auth(path, "Basic cm9vdDpmaXh0dXJlOnBhc3MA"));
    hash = crypt_r("other-pass", "$6$test-salt$", &data);
    shadow(path, hash);
    check("changed shadow immediately rejects old password", !auth(path, good));
    const char *other = "Basic cm9vdDpvdGhlci1wYXNz"; /* root:other-pass */
    check("changed shadow accepts new password", auth(path, other));
    unsigned b2 = rtsp_auth_crypt_calls;
    check("rotated password then served from the cache", auth(path, other) && rtsp_auth_crypt_calls == b2);
    shadow(path, "");
    check("empty hash fails closed", !auth(path, good));
    check("empty hash fails closed even for the cached credential", !auth(path, other));
    shadow(path, "*");
    check("star hash fails closed", !auth(path, good));
    check("star hash fails closed even for the cached credential", !auth(path, other));
    shadow(path, "!$6$test-salt$locked");
    check("locked hash fails closed", !auth(path, good));
    check("locked hash fails closed even for the cached credential", !auth(path, other));
    fixture(path, "rtsp.auth=off\n");
    check("rtsp.auth=off bypass", rtsp_auth_allowed(rtsp_auth_config(path), path, NULL, 0));
    fixture(path, "rtsp.auth=off\nrtsp.auth=bogus\n");
    check("invalid override defaults on", rtsp_auth_config(path));
    fixture(path, "rtsp.auth=on\n");
    check("explicit on", rtsp_auth_config(path));
    unlink(path);
    check("missing shadow fails closed", !auth(path, good));
    check("missing config defaults on", rtsp_auth_config(path));
    printf("RTSP auth unit: %u pass, %u fail\n", passed, failed);
    return failed != 0;
}
