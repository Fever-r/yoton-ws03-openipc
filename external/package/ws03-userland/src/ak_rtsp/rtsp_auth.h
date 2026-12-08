#ifndef WS03_RTSP_AUTH_H
#define WS03_RTSP_AUTH_H

#include <stdbool.h>
#include <stddef.h>

/* The header is a slice, not a NUL-terminated C string. */
bool rtsp_auth_allowed(bool enabled, const char *shadow, const char *header, size_t len);
bool rtsp_auth_config(const char *path);
bool ws03_password_matches(const char *shadow, const char *password);
/* crypt_r() calls so far: host tests prove the verified-credential cache works. */
extern unsigned rtsp_auth_crypt_calls;

#endif
