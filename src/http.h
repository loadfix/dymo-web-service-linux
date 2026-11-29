#ifndef DYMO_HTTP_H
#define DYMO_HTTP_H

#include <stdbool.h>
#include <stddef.h>

// URL-decode `in` (len bytes) into a freshly malloc'd NUL-terminated string.
// Returns NULL on OOM. '+' is decoded to ' ' per application/x-www-form-urlencoded.
char *url_decode(const char *in, size_t len);

// Iterate application/x-www-form-urlencoded body. For each key, if it matches
// `name` exactly, return the URL-decoded value (malloc'd). Returns NULL if not
// found. Caller frees.
char *form_get(const char *body, size_t body_len, const char *name);

// True iff `origin` (olen bytes, as presented in the request header) is an
// exact, byte-for-byte match for one of the comma-separated entries in
// `allowlist`. Whitespace around entries is tolerated. An empty origin or an
// empty allowlist never matches. Shared by both listeners so the HTTP and
// HTTPS paths cannot drift apart.
bool origin_allowed(const char *allowlist, const char *origin, size_t olen);

// Longest Access-Control-Request-Headers value we are willing to echo back
// in Access-Control-Allow-Headers. The DYMO framework sends a handful of
// short header names; anything longer is not a browser preflight and must not
// be reflected into a fixed-size response buffer.
#define DYMO_MAX_ACRH_ECHO 1024

#endif
