// Regression test for the HTTPS response-writer stack overflow (finding 2).
//
// The old writer did `off += snprintf(buf + off, sizeof(buf) - off, ...)` and
// trusted snprintf's return value. A long Access-Control-Request-Headers
// (echoed verbatim on a preflight, with a spoofed allowlisted Origin) pushed
// `off` past the 8 KiB buffer; the next call then computed `sizeof(buf) - off`
// as a wrapped size_t and wrote past the end. format_response_head() is the
// extracted, connection-free header builder; this drives it with a 10 KiB
// ACRH. Built with ASan, the old logic aborts; the fix returns -1 and never
// writes past the buffer.
#include "../src/tls_server.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

int main(void) {
    const size_t cap = 8192;                 // same as write_response's buf
    char *buf = malloc(cap);                 // heap so ASan has redzones
    const char *origin = "https://www.cellartracker.com";
    size_t off;

    // 1. Oversized preflight: a 10 KiB requested-headers value. Pre-fix this
    //    was echoed verbatim and overflowed the buffer. Post-fix it exceeds
    //    DYMO_MAX_ACRH_ECHO, so it is NOT reflected: the response stays
    //    bounded (rc==0, off<cap) and the attacker's bytes never appear.
    size_t acrh_len = 10240;
    char *acrh = malloc(acrh_len);
    memset(acrh, 'a', acrh_len);
    off = 123;  // deliberately non-zero; the function resets it
    int rc = format_response_head(buf, cap, &off, 204, "No Content",
                                  origin, strlen(origin),
                                  /*origin_allowed*/ true, /*preflight*/ true,
                                  acrh, acrh_len, NULL, 0);
    CHECK(rc == 0);
    CHECK(off < cap);
    buf[off] = '\0';
    CHECK(strstr(buf, "aaaaaaaaaa") == NULL);  // oversized value not echoed
    CHECK(strstr(buf, "Access-Control-Allow-Headers: Content-Type\r\n") != NULL);
    free(acrh);

    // 2. An at-cap ACRH (exactly DYMO_MAX_ACRH_ECHO bytes) IS echoed and
    //    still fits — the boundary is inclusive and safe.
    char *cap_acrh = malloc(DYMO_MAX_ACRH_ECHO);
    memset(cap_acrh, 'b', DYMO_MAX_ACRH_ECHO);
    rc = format_response_head(buf, cap, &off, 204, "No Content",
                              origin, strlen(origin), true, true,
                              cap_acrh, DYMO_MAX_ACRH_ECHO, NULL, 0);
    CHECK(rc == 0);
    CHECK(off < cap);
    free(cap_acrh);

    // 3. A normal preflight is well-formed.
    const char *ok_acrh = "Content-Type, X-Requested-With";
    rc = format_response_head(buf, cap, &off, 204, "No Content",
                              origin, strlen(origin), true, true,
                              ok_acrh, strlen(ok_acrh), NULL, 0);
    CHECK(rc == 0);
    CHECK(off < cap);
    buf[off] = '\0';
    CHECK(strstr(buf, "HTTP/1.1 204 No Content\r\n") == buf);
    CHECK(strstr(buf, "Access-Control-Allow-Origin: https://www.cellartracker.com") != NULL);
    CHECK(strstr(buf, "Access-Control-Allow-Headers: Content-Type, X-Requested-With") != NULL);

    // 4. A too-small buffer must be refused (-1), never written past. ASan
    //    guards the redzone; this exercises buf_appendf's bounds check.
    rc = format_response_head(buf, 32, &off, 200, "OK", NULL, 0, false, false,
                              NULL, 0, "text/plain; charset=utf-8", 4);
    CHECK(rc == -1);

    free(buf);
    if (fails) { fprintf(stderr, "%d check(s) failed\n", fails); return 1; }
    printf("test_response_head: OK\n");
    return 0;
}
