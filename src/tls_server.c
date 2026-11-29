// Native LibreSSL-libtls HTTPS listener.
//
// Why not use mongoose's TLS? mongoose's OpenSSL-compat BIO calls send() per
// TLS record, producing fragmented TCP packets (Handshake ServerHello in
// 6 small frames instead of one). The DYMO framework's XHR state machine
// stalls on that fragmentation. libtls writes directly to the socket fd and
// lets the kernel coalesce normally, so the wire behaviour matches what
// Python's uvicorn produces.
//
// Threading model: one OS thread per accepted connection, detached. Each
// thread handles exactly one HTTP request/response then closes. The number
// of live workers is capped (MAX_WORKERS) and every socket carries a
// read/write timeout, so an idle or slow client cannot pin a thread forever.

#include "tls_server.h"
#include "http.h"
#include "log.h"
#include "print_job.h"

#include <tls.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// Physical cap on bytes we buffer per connection. The configured
// cfg->max_body_bytes (default 256 KiB) is applied on top of this; whichever
// is smaller wins, and anything larger is rejected with 413.
#define MAX_BODY_BYTES (512 * 1024)
#define MAX_HEADER_BYTES (16 * 1024)
// Per-socket read/write timeout. A client that connects and goes quiet
// (or trickles bytes) is dropped after this long without progress.
#define IO_TIMEOUT_SEC 10
// Upper bound on concurrently live connection threads. Each one holds a
// ~528 KiB buffer plus its stack; a label batch is a few sequential
// requests, so a small number is plenty. Excess connections are closed
// at accept time.
#define MAX_WORKERS 16

static int g_live_workers = 0;

// --- Connection helpers ---------------------------------------------------

typedef struct {
    struct tls *ctx;
    time_t deadline;  // wall-clock time after which the connection is abandoned
    char read_buf[MAX_HEADER_BYTES + MAX_BODY_BYTES + 1];
    size_t read_len;
} conn_t;

// libtls reports a socket timeout (SO_RCVTIMEO/SO_SNDTIMEO firing, errno
// EAGAIN) as TLS_WANT_POLLIN/POLLOUT, exactly as it would for a non-blocking
// socket. Every WANT_* retry loop therefore checks the connection deadline
// so a peer that never sends (or never reads) is dropped instead of spinning.
// Returns true when the request has run out of time.
static bool conn_expired(const conn_t *conn) {
    return time(NULL) > conn->deadline;
}

// Read at least `min` more bytes into conn->read_buf. Returns bytes now
// buffered, or -1 on error/EOF/timeout.
static ssize_t conn_read_more(conn_t *conn, size_t min_additional) {
    size_t target = conn->read_len + min_additional;
    if (target > sizeof(conn->read_buf) - 1) return -1;

    while (conn->read_len < target) {
        ssize_t n = tls_read(conn->ctx,
                             conn->read_buf + conn->read_len,
                             sizeof(conn->read_buf) - 1 - conn->read_len);
        if (n == TLS_WANT_POLLIN || n == TLS_WANT_POLLOUT) {
            if (conn_expired(conn)) return -1;
            continue;
        }
        if (n <= 0) return -1;
        conn->read_len += (size_t)n;
    }
    return (ssize_t)conn->read_len;
}

// Read until we see "\r\n\r\n" (end of headers) or the buffer fills. Returns
// offset of the first body byte, or -1 on error/oversize.
static ssize_t read_until_headers(conn_t *conn) {
    while (1) {
        char *hdr_end = NULL;
        if (conn->read_len >= 4) {
            // Search only the most recently-added region; extend backwards
            // by 3 bytes to catch a CRLFCRLF split across reads.
            conn->read_buf[conn->read_len] = '\0';
            hdr_end = strstr(conn->read_buf, "\r\n\r\n");
        }
        if (hdr_end) return (hdr_end - conn->read_buf) + 4;
        if (conn->read_len >= MAX_HEADER_BYTES) return -1;

        ssize_t n = tls_read(conn->ctx,
                             conn->read_buf + conn->read_len,
                             sizeof(conn->read_buf) - 1 - conn->read_len);
        if (n == TLS_WANT_POLLIN || n == TLS_WANT_POLLOUT) {
            if (conn_expired(conn)) return -1;
            continue;
        }
        if (n <= 0) return -1;
        conn->read_len += (size_t)n;
    }
}

// Case-insensitive header lookup in the request header block [buf, buf+hdr_len).
// Sets *val_start and *val_len on success.
static bool find_header(const char *buf, size_t len, const char *name,
                        const char **val_start, size_t *val_len) {
    size_t nlen = strlen(name);
    const char *p = buf;
    const char *end = buf + len;
    while (p < end) {
        const char *line_end = memchr(p, '\n', end - p);
        if (!line_end) break;
        size_t line_len = line_end - p;
        if (line_len > 0 && p[line_len - 1] == '\r') line_len--;
        if (line_len > nlen && p[nlen] == ':' && strncasecmp(p, name, nlen) == 0) {
            const char *v = p + nlen + 1;
            while (v < p + line_len && (*v == ' ' || *v == '\t')) v++;
            *val_start = v;
            *val_len = (p + line_len) - v;
            return true;
        }
        p = line_end + 1;
    }
    return false;
}

// Write all bytes via tls_write, looping on TLS_WANT_*. Returns 0 on success.
static int conn_write_all(conn_t *conn, const void *buf, size_t len) {
    const char *p = buf;
    while (len > 0) {
        ssize_t n = tls_write(conn->ctx, p, len);
        if (n == TLS_WANT_POLLIN || n == TLS_WANT_POLLOUT) {
            if (conn_expired(conn)) return -1;
            continue;
        }
        if (n < 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

// Bounded formatted append into a fixed buffer. `*off` is advanced only when
// the whole formatted string fit; on overflow it is left untouched and -1 is
// returned. This replaces the earlier `off += snprintf(...)` chain, which
// accepted snprintf's would-be length: an attacker-sized header pushed `off`
// past the buffer and the next call computed `sizeof(buf) - off` as a wrapped
// size_t, writing past the end of the stack buffer.
__attribute__((format(printf, 4, 5)))
static int buf_appendf(char *buf, size_t cap, size_t *off, const char *fmt, ...) {
    if (*off >= cap) return -1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *off) return -1;
    *off += (size_t)n;
    return 0;
}

// Format the complete HTTP/1.1 response header block into buf[0..cap).
// *off is left at the end of the headers. Returns 0 on success, -1 if the
// headers did not fit (buf is never written past cap). Pure and
// connection-free so it can be unit-tested directly for the overflow that
// the old snprintf-return chain allowed; see tests/test_response_head.c.
static int format_response_head(char *buf, size_t cap, size_t *off,
                                int code, const char *status_text,
                                const char *origin, size_t origin_len,
                                bool origin_allowed_flag,
                                bool is_preflight,
                                const char *acrh, size_t acrh_len,
                                const char *ctype, size_t body_len) {
    *off = 0;

    char date[64];
    time_t now = time(NULL);
    struct tm gmt;
    gmtime_r(&now, &gmt);
    strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &gmt);

    if (buf_appendf(buf, cap, off,
                    "HTTP/1.1 %d %s\r\n"
                    "Date: %s\r\n"
                    "Server: dymo-web-service\r\n",
                    code, status_text, date) != 0) return -1;

    if (origin_allowed_flag) {
        if (buf_appendf(buf, cap, off,
                        "Access-Control-Allow-Origin: %.*s\r\n"
                        "Access-Control-Allow-Credentials: true\r\n"
                        "Vary: Origin\r\n",
                        (int)origin_len, origin) != 0) return -1;
        if (is_preflight) {
            // Echo the requested headers only when they look like a browser
            // preflight; a raw client can send any Origin, so never reflect
            // an oversized value.
            const char *allow_hdrs = "Content-Type";
            size_t allow_len = strlen(allow_hdrs);
            if (acrh && acrh_len > 0 && acrh_len <= DYMO_MAX_ACRH_ECHO) {
                allow_hdrs = acrh;
                allow_len = acrh_len;
            }
            if (buf_appendf(buf, cap, off,
                            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                            "Access-Control-Allow-Headers: %.*s\r\n"
                            "Access-Control-Allow-Private-Network: true\r\n"
                            "Access-Control-Allow-Local-Network: true\r\n"
                            "Access-Control-Max-Age: 600\r\n",
                            (int)allow_len, allow_hdrs) != 0) return -1;
        }
    }
    if (ctype) {
        if (buf_appendf(buf, cap, off, "Content-Type: %s\r\n", ctype) != 0) return -1;
    }
    if (buf_appendf(buf, cap, off,
                    "Content-Length: %zu\r\n\r\n", body_len) != 0) return -1;
    return 0;
}

// Build one complete HTTP/1.1 response into a caller-provided buffer and
// conn_write_all it in a single tls_write sequence. Coalescing into one
// buffer means libtls emits one (or very few) TCP segments — crucial for
// matching Python's on-wire behaviour.
static int write_response(conn_t *conn,
                          const server_cfg_t *cfg,
                          int code,
                          const char *status_text,
                          const char *origin, size_t origin_len,
                          bool origin_allowed_flag,
                          bool is_preflight,
                          const char *acrh, size_t acrh_len,
                          const char *ctype,
                          const void *body, size_t body_len) {
    char buf[8192];
    size_t off = 0;
    (void)cfg;

    if (format_response_head(buf, sizeof(buf), &off, code, status_text,
                             origin, origin_len, origin_allowed_flag,
                             is_preflight, acrh, acrh_len, ctype, body_len) != 0) {
        LOG_WARN("response headers too large for %d %s; dropping connection",
                 code, status_text);
        return -1;
    }

    // Single write: header + body in one coalesced buffer.
    if (body_len > 0 && off + body_len <= sizeof(buf)) {
        memcpy(buf + off, body, body_len);
        return conn_write_all(conn, buf, off + body_len);
    }
    // Header first, then body separately (only for large bodies).
    if (conn_write_all(conn, buf, off) != 0) return -1;
    if (body_len > 0) return conn_write_all(conn, body, body_len);
    return 0;
}

// --- HTTP request dispatch ------------------------------------------------

static const char *status_phrase(int code) {
    switch (code) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        default:  return "Error";
    }
}

// Parse request line + header block. On success sets method, uri, origin, acrh,
// content_length, and hdr_end. Returns 0 on success.
typedef struct {
    const char *method;  size_t method_len;
    const char *uri;     size_t uri_len;
    const char *origin;  size_t origin_len;
    const char *acrh;    size_t acrh_len;  // Access-Control-Request-Headers
    long content_length;                   // -1 if absent
    size_t header_block_end;               // offset into conn->read_buf
} parsed_req_t;

static int parse_request_line(const char *buf, size_t len,
                              parsed_req_t *out) {
    // First line: METHOD SP URI SP PROTO CRLF
    const char *line_end = memchr(buf, '\n', len);
    if (!line_end) return -1;
    size_t line_len = line_end - buf;
    if (line_len > 0 && buf[line_len - 1] == '\r') line_len--;
    const char *sp1 = memchr(buf, ' ', line_len);
    if (!sp1) return -1;
    const char *sp2 = memchr(sp1 + 1, ' ', line_len - (sp1 - buf) - 1);
    if (!sp2) return -1;
    out->method     = buf;
    out->method_len = sp1 - buf;
    out->uri        = sp1 + 1;
    out->uri_len    = sp2 - (sp1 + 1);
    return 0;
}

// Handle one complete HTTP request. Returns 0 to keep connection open.
static int handle_request(conn_t *conn, const server_cfg_t *cfg,
                          const parsed_req_t *req, const char *body,
                          size_t body_len) {
    bool origin_ok = false;
    if (req->origin_len > 0 &&
        origin_allowed(cfg->allowed_origins, req->origin, req->origin_len)) {
        origin_ok = true;
    }

    bool is_options = req->method_len == 7 &&
                      memcmp(req->method, "OPTIONS", 7) == 0;
    bool is_get     = req->method_len == 3 &&
                      memcmp(req->method, "GET",     3) == 0;
    bool is_post    = req->method_len == 4 &&
                      memcmp(req->method, "POST",    4) == 0;

    // --- OPTIONS preflight ---
    if (is_options) {
        LOG_INFO("OPTIONS %.*s", (int)req->uri_len, req->uri);
        return write_response(conn, cfg, 204, status_phrase(204),
                              req->origin, req->origin_len,
                              origin_ok, true,
                              req->acrh, req->acrh_len,
                              NULL, NULL, 0);
    }

    // --- Route matching ---
    const char *uri = req->uri;
    size_t ul = req->uri_len;
    LOG_INFO("%.*s %.*s",
             (int)req->method_len, req->method,
             (int)ul, uri);

    if (is_get && ul == 1 && uri[0] == '/') {
        const char *b = "DYMO Web Service (Linux emulator, C, libtls)";
        return write_response(conn, cfg, 200, status_phrase(200),
                              req->origin, req->origin_len,
                              origin_ok, false, NULL, 0,
                              "text/plain; charset=utf-8", b, strlen(b));
    }
    if (is_get && ul == strlen("/DYMO/DLS/Printing/Check") &&
        memcmp(uri, "/DYMO/DLS/Printing/Check", ul) == 0) {
        return write_response(conn, cfg, 200, status_phrase(200),
                              req->origin, req->origin_len,
                              origin_ok, false, NULL, 0,
                              "text/plain; charset=utf-8", "true", 4);
    }
    if (is_get && ul == strlen("/DYMO/DLS/Printing/StatusConnected") &&
        memcmp(uri, "/DYMO/DLS/Printing/StatusConnected", ul) == 0) {
        return write_response(conn, cfg, 200, status_phrase(200),
                              req->origin, req->origin_len,
                              origin_ok, false, NULL, 0,
                              "text/plain; charset=utf-8", "true", 4);
    }
    if (is_get && ul == strlen("/DYMO/DLS/Printing/GetPrinters") &&
        memcmp(uri, "/DYMO/DLS/Printing/GetPrinters", ul) == 0) {
        char xml[1024];
        const char *name = cfg->reported_name ? cfg->reported_name
                                              : "DYMO LabelWriter 450 Turbo";
        int n = snprintf(xml, sizeof(xml),
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<Printers>\n"
            "  <LabelWriterPrinter>\n"
            "    <Name>%s</Name>\n"
            "    <ModelName>%s</ModelName>\n"
            "    <IsConnected>True</IsConnected>\n"
            "    <IsLocal>True</IsLocal>\n"
            "    <IsTwinTurbo>False</IsTwinTurbo>\n"
            "  </LabelWriterPrinter>\n"
            "</Printers>\n", name, name);
        return write_response(conn, cfg, 200, status_phrase(200),
                              req->origin, req->origin_len,
                              origin_ok, false, NULL, 0,
                              "application/xml", xml, (size_t)n);
    }
    // A browser always sends Origin on a cross-site POST. If it is present
    // and not allowlisted, refuse before touching the body: a form-encoded
    // POST needs no preflight, so CORS headers alone would let any page
    // print (the browser would merely hide the response). Requests with no
    // Origin (curl, local tooling) are unaffected.
    if (is_post && req->origin_len > 0 && !origin_ok) {
        LOG_WARN("refusing POST %.*s from origin %.*s (not in allowlist)",
                 (int)ul, uri, (int)req->origin_len, req->origin);
        const char *msg = "origin not allowed\n";
        return write_response(conn, cfg, 403, status_phrase(403),
                              req->origin, req->origin_len,
                              false, false, NULL, 0,
                              "text/plain; charset=utf-8", msg, strlen(msg));
    }
    if (is_post && ul == strlen("/DYMO/DLS/Printing/RenderLabel") &&
        memcmp(uri, "/DYMO/DLS/Printing/RenderLabel", ul) == 0) {
        // Empty body — the framework doesn't parse it.
        return write_response(conn, cfg, 200, status_phrase(200),
                              req->origin, req->origin_len,
                              origin_ok, false, NULL, 0,
                              "text/plain; charset=utf-8", "", 0);
    }
    if (is_post && ul == strlen("/DYMO/DLS/Printing/PrintLabel") &&
        memcmp(uri, "/DYMO/DLS/Printing/PrintLabel", ul) == 0) {
        bool ok = print_job_run(cfg, body, body_len);
        const char *body_out = ok ? "true" : "false";
        int code = ok ? 200 : 500;
        return write_response(conn, cfg, code, status_phrase(code),
                              req->origin, req->origin_len,
                              origin_ok, false, NULL, 0,
                              "text/plain; charset=utf-8",
                              body_out, strlen(body_out));
    }

    const char *nf = "Not found";
    return write_response(conn, cfg, 404, status_phrase(404),
                          req->origin, req->origin_len,
                          origin_ok, false, NULL, 0,
                          "text/plain", nf, strlen(nf));
}

// Worker thread argv.
typedef struct {
    struct tls *listen_ctx;
    int client_fd;
    const server_cfg_t *cfg;
} worker_arg_t;

static void *worker(void *a) {
    worker_arg_t *wa = (worker_arg_t *)a;
    conn_t conn = {0};
    // Whole-request budget: handshake + headers + body + response. Each
    // individual socket op is additionally bounded by IO_TIMEOUT_SEC.
    conn.deadline = time(NULL) + 3 * IO_TIMEOUT_SEC;

    if (tls_accept_socket(wa->listen_ctx, &conn.ctx, wa->client_fd) != 0) {
        LOG_WARN("tls_accept_socket: %s", tls_error(wa->listen_ctx));
        close(wa->client_fd);
        free(wa);
        __atomic_fetch_sub(&g_live_workers, 1, __ATOMIC_SEQ_CST);
        return NULL;
    }

    // Force the handshake to complete up front so any handshake failure is
    // surfaced before we try to dispatch. libtls will otherwise run it
    // on first read/write.
    int hs;
    while ((hs = tls_handshake(conn.ctx)) == TLS_WANT_POLLIN ||
           hs == TLS_WANT_POLLOUT) {
        if (conn_expired(&conn)) { hs = -1; break; }
    }
    if (hs != 0) {
        LOG_WARN("tls_handshake: %s", tls_error(conn.ctx));
        goto done;
    }

    // Read until end of headers.
    ssize_t body_off = read_until_headers(&conn);
    if (body_off < 0) goto done;

    parsed_req_t req = {0};
    if (parse_request_line(conn.read_buf, body_off, &req) != 0) goto done;

    const char *hdr_block = conn.read_buf;
    size_t hdr_block_len = (size_t)body_off;
    if (find_header(hdr_block, hdr_block_len, "Origin",
                    &req.origin, &req.origin_len)) {}
    if (find_header(hdr_block, hdr_block_len, "Access-Control-Request-Headers",
                    &req.acrh, &req.acrh_len)) {}
    req.content_length = -1;
    const char *cl_v; size_t cl_l;
    if (find_header(hdr_block, hdr_block_len, "Content-Length", &cl_v, &cl_l)) {
        char tmp[32];
        size_t n = cl_l < sizeof(tmp) - 1 ? cl_l : sizeof(tmp) - 1;
        memcpy(tmp, cl_v, n); tmp[n] = '\0';
        req.content_length = strtol(tmp, NULL, 10);
    }

    // Read the body if any.
    const char *body_ptr = NULL;
    size_t body_len = 0;
    if (req.content_length > 0) {
        size_t cap = wa->cfg->max_body_bytes < (size_t)MAX_BODY_BYTES
                     ? wa->cfg->max_body_bytes : (size_t)MAX_BODY_BYTES;
        if ((unsigned long)req.content_length > cap) {
            const char *msg = "body too large\n";
            write_response(&conn, wa->cfg, 413, status_phrase(413),
                           NULL, 0, false, false, NULL, 0,
                           "text/plain", msg, strlen(msg));
            goto done;
        }
        size_t already = conn.read_len - (size_t)body_off;
        size_t need = (size_t)req.content_length > already
                      ? (size_t)req.content_length - already : 0;
        if (need > 0) {
            if (conn_read_more(&conn, need) < 0) goto done;
        }
        body_ptr = conn.read_buf + body_off;
        body_len = (size_t)req.content_length;
    }

    handle_request(&conn, wa->cfg, &req, body_ptr, body_len);

done:
    if (conn.ctx) {
        // libtls close is two-phase; spin on WANT_*.
        int rc;
        while ((rc = tls_close(conn.ctx)) == TLS_WANT_POLLIN ||
               rc == TLS_WANT_POLLOUT) {
            if (conn_expired(&conn)) break;
        }
        tls_free(conn.ctx);
    }
    close(wa->client_fd);
    free(wa);
    __atomic_fetch_sub(&g_live_workers, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

// --- Public entry point ---------------------------------------------------

int tls_server_run(const server_cfg_t *cfg, volatile int *running) {
    if (tls_init() != 0) {
        LOG_ERROR("tls_init failed");
        return -1;
    }

    struct tls_config *tc = tls_config_new();
    if (!tc) { LOG_ERROR("tls_config_new failed"); return -1; }

    if (tls_config_set_cert_file(tc, cfg->cert_path) != 0) {
        LOG_ERROR("tls_config_set_cert_file(%s): %s", cfg->cert_path,
                  tls_config_error(tc));
        tls_config_free(tc); return -1;
    }
    if (tls_config_set_key_file(tc, cfg->key_path) != 0) {
        LOG_ERROR("tls_config_set_key_file(%s): %s", cfg->key_path,
                  tls_config_error(tc));
        tls_config_free(tc); return -1;
    }
    // tls_server contexts do not require client certs by default, so there's
    // no verification to disable.

    struct tls *listen_ctx = tls_server();
    if (!listen_ctx) {
        LOG_ERROR("tls_server failed");
        tls_config_free(tc); return -1;
    }
    if (tls_configure(listen_ctx, tc) != 0) {
        LOG_ERROR("tls_configure: %s", tls_error(listen_ctx));
        tls_free(listen_ctx); tls_config_free(tc); return -1;
    }
    tls_config_free(tc);  // ref-counted; listen_ctx keeps its own

    // Bind + listen.
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) { LOG_ERROR("socket: %s", strerror(errno)); return -1; }
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)cfg->https_port);
    if (inet_pton(AF_INET, cfg->bind_addr, &sa.sin_addr) != 1) {
        LOG_ERROR("invalid bind address: %s", cfg->bind_addr);
        close(sfd); return -1;
    }
    if (bind(sfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        LOG_ERROR("bind(%s:%d): %s", cfg->bind_addr, cfg->https_port,
                  strerror(errno));
        close(sfd); return -1;
    }
    if (listen(sfd, 128) != 0) {
        LOG_ERROR("listen: %s", strerror(errno));
        close(sfd); return -1;
    }
    LOG_INFO("listening HTTPS %s:%d (libtls, cert=%s)",
             cfg->bind_addr, cfg->https_port, cfg->cert_path);

    // Make the listen socket non-blocking so accept() can honour *running.
    int flags = fcntl(sfd, F_GETFL, 0);
    fcntl(sfd, F_SETFL, flags | O_NONBLOCK);

    while (*running) {
        struct sockaddr_in cli;
        socklen_t cli_len = sizeof(cli);
        int cfd = accept(sfd, (struct sockaddr *)&cli, &cli_len);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000000 }; // 100ms
                nanosleep(&ts, NULL);
                continue;
            }
            if (errno == EINTR) continue;
            LOG_WARN("accept: %s", strerror(errno));
            continue;
        }

        // Bound the number of live connection threads. Beyond the cap we
        // drop the connection at accept time rather than queue it; a label
        // batch is a few sequential requests and never needs this many.
        if (__atomic_load_n(&g_live_workers, __ATOMIC_SEQ_CST) >= MAX_WORKERS) {
            LOG_WARN("too many concurrent HTTPS connections (%d); dropping one",
                     MAX_WORKERS);
            close(cfd);
            continue;
        }

        // Per-connection: blocking IO again (inside libtls). TCP_NODELAY off —
        // we want Nagle to coalesce if anything.
        int zero = 0;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &zero, sizeof(zero));
        // Read/write timeouts so a silent or trickling peer cannot hold a
        // worker thread (and its buffer) indefinitely. libtls surfaces the
        // timeout as a read/write error and the worker closes.
        struct timeval tv = { .tv_sec = IO_TIMEOUT_SEC, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        worker_arg_t *wa = malloc(sizeof(*wa));
        if (!wa) { close(cfd); continue; }
        wa->listen_ctx = listen_ctx;
        wa->client_fd = cfd;
        wa->cfg = cfg;

        __atomic_fetch_add(&g_live_workers, 1, __ATOMIC_SEQ_CST);
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, worker, wa) != 0) {
            LOG_WARN("pthread_create: %s", strerror(errno));
            close(cfd);
            free(wa);
            __atomic_fetch_sub(&g_live_workers, 1, __ATOMIC_SEQ_CST);
        }
        pthread_attr_destroy(&attr);
    }

    close(sfd);
    tls_free(listen_ctx);
    return 0;
}
