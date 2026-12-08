#include "rtsp_auth.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    char line[65]; /* 63 bytes, newline, NUL */
    if (!fgets(line, sizeof(line), stdin)) return 1;
    char *end = strchr(line, '\n');
    if (!end) return 1;
    *end = '\0';
    return !ws03_password_matches("/etc/shadow", line);
}
