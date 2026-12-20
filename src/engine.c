#include "common.h"
#include "certs_pem.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* ============================================================================
 * FlowDL v1.0.18 — Proven PS5 FW 13.60 libSceHttp Sequential Sliding-Window Engine
 * - Uses libSceHttp (HTTP/1.1) — NOT libSceHttp2
 * - Loads 121 embedded Mozilla root CAs via sceHttpsLoadCert
 * - NEVER calls sceHttpsDisableOption (hangs/crashes FW 13.60)
 * - Uses 512 KB worker stacks (same as PS5-Download-Manager)
 * - Supports 1..64 concurrent HTTP/1.1 keep-alive connections
 * - Writes 100% SEQUENTIALLY from offset 0 -> EOF using a bounded 2 MB sliding window
 *   so exFAT/USB drives NEVER stall zero-filling multi-GB sparse gaps!
 * - Updates live received bytes on every sceHttpReadData() so UI never sits at 0 B!
 * ============================================================================ */

int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
int sceSslInit(size_t pool_size);
int sceHttpInit(int net_pool, int ssl_ctx, size_t pool_size);
int sceHttpCreateTemplate(int http_ctx, const char *user_agent, int http_ver, int auto_proxy);
int sceHttpDeleteTemplate(int tmpl);
int sceHttpCreateConnectionWithURL(int tmpl, const char *url, int keepalive);
int sceHttpDeleteConnection(int conn);
int sceHttpCreateRequestWithURL2(int conn, const char *method, const char *url, uint64_t content_length);
int sceHttpDeleteRequest(int req);
int sceHttpAbortRequest(int req);
int sceHttpAddRequestHeader(int id, const char *name, const char *value, uint32_t mode);
int sceHttpSendRequest(int req, const void *data, size_t size);
int sceHttpGetStatusCode(int req, int *status);
int sceHttpGetAllResponseHeaders(int req, char **headers, size_t *size);
int sceHttpReadData(int req, void *data, size_t size);
int sceHttpSetAutoRedirect(int id, int enable);
int sceHttpSetConnectTimeOut(int id, uint32_t usec);
int sceHttpSetRecvTimeOut(int id, uint32_t usec);
int sceHttpSetSendTimeOut(int id, uint32_t usec);
int sceHttpSetResolveTimeOut(int id, uint32_t usec);
int sceHttpSetResponseHeaderMaxSize(int id, size_t size);

typedef int (*https_cb_t)(int ssl_ctx, unsigned int verify_err, void *const certs[], int cert_num, void *arg);
int sceHttpsSetSslCallback(int id, https_cb_t cb, void *arg);

typedef struct {
    const char *ptr;
    size_t size;
} ssl_data_t;

int sceHttpsLoadCert(int http_ctx, int ca_num, const ssl_data_t **ca_list,
                     const ssl_data_t *cert, const ssl_data_t *key);

#define HTTP_VER_1_1      2
#define HEADER_OVERWRITE  0
#define HDR_MAX           (64 * 1024)
#define NET_POOL_SIZE     (256 * 1024)
#define SSL_POOL_SIZE     (16 * 1024 * 1024)
#define HTTP_POOL_SIZE    (8 * 1024 * 1024)
#define RCVBUF_WANT       (512 * 1024)
#define WORKER_STACK_SZ   (512 * 1024)
#define WIN_CHUNK_SIZE    (2 * 1024 * 1024)  /* 2 MB sequential chunks (64 * 2 MB = 128 MB max RAM) */
#define STREAM_BUF_SIZE   (1024 * 1024)      /* 1 MB buffer for non-range streams */
#define MIN_MULTI_BYTES   (4 * 1024 * 1024)
#define MAX_HOPS          10
#define FLOWDL_UA         "PS5-Download-Manager FlowDL/1.0"
#define MAX_CHUNK_FAILS   6

static int g_net_mem_id = -1;
static int g_ssl_ctx_id = -1;
static int g_http_ctx_id = -1;
static int g_rcvbuf_logs = 0;
static pthread_mutex_t g_http_alloc_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_rcvbuf_mtx = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    int tmpl;
    int conn;
    int req;
    int status;
    char *hdrs;
    size_t hdr_len;
} HttpHandle;

static int ssl_accept_any(int ssl_ctx, unsigned int verify_err,
                          void *const certs[], int cert_num, void *arg) {
    (void)ssl_ctx;
    (void)verify_err;
    (void)certs;
    (void)cert_num;
    (void)arg;
    return 0;
}

static void raise_rcvbuf_throttled(void) {
    pthread_mutex_lock(&g_rcvbuf_mtx);
    if (g_rcvbuf_logs >= 6) {
        pthread_mutex_unlock(&g_rcvbuf_mtx);
        return;
    }
    int found = 0, raised = 0, before = 0, after = 0;
    for (int fd = 3; fd < 512; fd++) {
        int type = 0, cur = 0;
        socklen_t len = sizeof(type);
        struct sockaddr_storage peer;
        socklen_t plen = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_STREAM) continue;
        if (getpeername(fd, (struct sockaddr *)&peer, &plen) != 0) continue;
        found++;
        len = sizeof(cur);
        if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &cur, &len) != 0 || cur >= RCVBUF_WANT) continue;
        int want = RCVBUF_WANT;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want));
        int now = 0;
        len = sizeof(now);
        getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &now, &len);
        if (now > cur) raised++;
        before = cur;
        after = now;
    }
    g_rcvbuf_logs++;
    pthread_mutex_unlock(&g_rcvbuf_mtx);
    log_msg("http", "rcvbuf: %d socket(s), %d raised (%d KB -> %d KB)",
            found, raised, before / 1024, after / 1024);
}

static int load_mozilla_roots(void) {
    static const char begin_m[] = "-----BEGIN CERTIFICATE-----";
    static const char end_m[]   = "-----END CERTIFICATE-----";
    const char *p = FLOWDL_CERTS_PEM;
    int count = 0;
    for (const char *q = p; (q = strstr(q, begin_m)) != NULL; q++) count++;
    if (count <= 0) return 0;

    ssl_data_t *items = (ssl_data_t *)calloc((size_t)count, sizeof(ssl_data_t));
    const ssl_data_t **ptrs = (const ssl_data_t **)calloc((size_t)count, sizeof(const ssl_data_t *));
    char *pool = (char *)malloc(FLOWDL_CERTS_PEM_LEN + (size_t)count + 2);
    if (!items || !ptrs || !pool) {
        free(items); free(ptrs); free(pool);
        return 0;
    }
    char *o = pool;
    int n = 0;
    for (const char *b; (b = strstr(p, begin_m)) != NULL && n < count; ) {
        const char *e = strstr(b, end_m);
        if (!e) break;
        e += sizeof(end_m) - 1;
        items[n].ptr = o;
        size_t clen = (size_t)(e - b);
        memcpy(o, b, clen);
        o += clen;
        *o++ = '\n';
        items[n].size = (size_t)(o - items[n].ptr);
        *o++ = '\0';
        ptrs[n] = &items[n];
        n++;
        p = e;
    }
    int r = sceHttpsLoadCert(g_http_ctx_id, n, ptrs, NULL, NULL);
    free(items);
    free(ptrs);
    free(pool);
    if (r == 0) {
        log_msg("http", "loaded %d Mozilla root CA(s)", n);
        return n;
    }
    log_msg("http", "sceHttpsLoadCert returned 0x%08x (will rely on SSL callback)", (unsigned)r);
    return 0;
}

int engine_init(void) {
    int r = sceNetInit();
    if (r < 0) log_msg("http", "sceNetInit 0x%08x (may already be up)", (unsigned)r);
    g_net_mem_id = sceNetPoolCreate("flowdl", NET_POOL_SIZE, 0);
    if (g_net_mem_id < 0) {
        log_msg("http", "sceNetPoolCreate failed: 0x%08x", (unsigned)g_net_mem_id);
        return -1;
    }
    g_ssl_ctx_id = sceSslInit(SSL_POOL_SIZE);
    if (g_ssl_ctx_id < 0) {
        log_msg("http", "sceSslInit(16 MB) failed 0x%08x, trying 4 MB", (unsigned)g_ssl_ctx_id);
        g_ssl_ctx_id = sceSslInit(4 * 1024 * 1024);
    }
    if (g_ssl_ctx_id < 0) {
        log_msg("http", "sceSslInit failed: 0x%08x", (unsigned)g_ssl_ctx_id);
        return -1;
    }
    g_http_ctx_id = sceHttpInit(g_net_mem_id, g_ssl_ctx_id, HTTP_POOL_SIZE);
    if (g_http_ctx_id < 0) {
        log_msg("http", "sceHttpInit failed: 0x%08x", (unsigned)g_http_ctx_id);
        return -1;
    }
    log_msg("http", "libSceHttp ready (ctx=%d ssl=%d net=%d)", g_http_ctx_id, g_ssl_ctx_id, g_net_mem_id);
    load_mozilla_roots();
    return 0;
}

void engine_term(void) {
    g_http_ctx_id = -1;
}

/* ---------- header & URL helpers ---------- */

static void strip_fragment(char *url) {
    char *h = strchr(url, '#');
    if (h) *h = '\0';
}

static bool get_hdr(const char *headers, size_t len, const char *name, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!headers || len == 0) return false;
    size_t nlen = strlen(name);
    size_t i = 0;
    while (i < len) {
        size_t e = i;
        while (e < len && headers[e] != '\n') e++;
        if (e - i > nlen && strncasecmp(headers + i, name, nlen) == 0 && headers[i + nlen] == ':') {
            size_t v = i + nlen + 1;
            size_t end = e;
            while (v < end && (headers[v] == ' ' || headers[v] == '\t')) v++;
            while (end > v && (headers[end - 1] == '\r' || headers[end - 1] == ' ' || headers[end - 1] == '\t')) end--;
            size_t k = (end - v < out_sz - 1) ? (end - v) : (out_sz - 1);
            memcpy(out, headers + v, k);
            out[k] = '\0';
            return true;
        }
        i = e + 1;
    }
    return false;
}

static bool parse_content_range(const char *val, int64_t *total_out) {
    *total_out = -1;
    const char *slash = strchr(val, '/');
    if (!slash) return false;
    slash++;
    if (!isdigit((unsigned char)*slash)) return false;
    *total_out = strtoll(slash, NULL, 10);
    return *total_out > 0;
}

static size_t url_origin_len(const char *url) {
    const char *s = strstr(url, "://");
    if (!s || s == url) return 0;
    s += 3;
    return (size_t)(s - url) + strcspn(s, "/?#");
}

static void resolve_url(const char *base, const char *loc, char *out, size_t out_sz) {
    if (url_origin_len(loc) > 0) {
        snprintf(out, out_sz, "%s", loc);
        return;
    }
    size_t olen = url_origin_len(base);
    if (olen == 0) {
        snprintf(out, out_sz, "%s", loc);
        return;
    }
    if (loc[0] == '/' && loc[1] == '/') {
        const char *sc = strstr(base, "://");
        snprintf(out, out_sz, "%.*s:%s", (int)(sc - base), base, loc);
    } else if (loc[0] == '/') {
        snprintf(out, out_sz, "%.*s%s", (int)olen, base, loc);
    } else {
        size_t pend = olen + strcspn(base + olen, "?#");
        size_t dend = olen;
        for (size_t i = olen; i < pend; i++) {
            if (base[i] == '/') dend = i + 1;
        }
        if (dend == olen) snprintf(out, out_sz, "%.*s/%s", (int)olen, base, loc);
        else snprintf(out, out_sz, "%.*s%s", (int)dend, base, loc);
    }
}

static bool looks_like_html_body(const char *buf, size_t len) {
    size_t i = (len >= 3 && memcmp(buf, "\xef\xbb\xbf", 3) == 0) ? 3 : 0;
    while (i < len && isspace((unsigned char)buf[i])) i++;
    return (len - i >= 14 && strncasecmp(buf + i, "<!doctype html", 14) == 0) ||
           (len - i >= 5 && strncasecmp(buf + i, "<html", 5) == 0);
}

static void http_close(HttpHandle *h) {
    if (!h) return;
    pthread_mutex_lock(&g_http_alloc_mtx);
    if (h->req >= 0) sceHttpDeleteRequest(h->req);
    if (h->conn >= 0) sceHttpDeleteConnection(h->conn);
    if (h->tmpl >= 0) sceHttpDeleteTemplate(h->tmpl);
    pthread_mutex_unlock(&g_http_alloc_mtx);
    free(h);
}

static HttpHandle *http_open_once(const char *url, const char *method, const char *range,
                                  const char *referer, const char *auth_bearer,
                                  const char *content_type, const char *body, size_t body_len,
                                  bool insecure, int *out_err_code, int *out_req_slot) {
    if (out_err_code) *out_err_code = 0;
    HttpHandle *h = (HttpHandle *)calloc(1, sizeof(HttpHandle));
    if (!h) return NULL;
    h->tmpl = h->conn = h->req = -1;

    pthread_mutex_lock(&g_http_alloc_mtx);
    h->tmpl = sceHttpCreateTemplate(g_http_ctx_id, FLOWDL_UA, HTTP_VER_1_1, 0);
    if (h->tmpl >= 0) {
        sceHttpSetResolveTimeOut(h->tmpl, 15 * 1000000U);
        sceHttpSetConnectTimeOut(h->tmpl, 20 * 1000000U);
        sceHttpSetSendTimeOut(h->tmpl, 20 * 1000000U);
        sceHttpSetRecvTimeOut(h->tmpl, 30 * 1000000U);
        sceHttpSetAutoRedirect(h->tmpl, 0);
        sceHttpSetResponseHeaderMaxSize(h->tmpl, HDR_MAX);
        if (insecure) sceHttpsSetSslCallback(h->tmpl, ssl_accept_any, NULL);
        h->conn = sceHttpCreateConnectionWithURL(h->tmpl, url, 1);
    }
    if (h->conn >= 0) {
        h->req = sceHttpCreateRequestWithURL2(h->conn, method ? method : "GET", url, body ? body_len : 0);
    }
    pthread_mutex_unlock(&g_http_alloc_mtx);

    if (h->req < 0) {
        int ec = (h->tmpl < 0) ? h->tmpl : (h->conn < 0) ? h->conn : h->req;
        if (out_err_code) *out_err_code = ec;
        http_close(h);
        return NULL;
    }

    if (range && range[0]) sceHttpAddRequestHeader(h->req, "Range", range, HEADER_OVERWRITE);
    if (referer && referer[0]) sceHttpAddRequestHeader(h->req, "Referer", referer, HEADER_OVERWRITE);
    if (auth_bearer && auth_bearer[0]) {
        char ah[320];
        snprintf(ah, sizeof(ah), "Bearer %s", auth_bearer);
        sceHttpAddRequestHeader(h->req, "Authorization", ah, HEADER_OVERWRITE);
    }
    if (content_type && content_type[0]) {
        sceHttpAddRequestHeader(h->req, "Content-Type", content_type, HEADER_OVERWRITE);
    }
    sceHttpAddRequestHeader(h->req, "Accept", "*/*", HEADER_OVERWRITE);

    if (out_req_slot) {
        pthread_mutex_lock(&g_mutex);
        *out_req_slot = h->req;
        pthread_mutex_unlock(&g_mutex);
    }

    int sr = sceHttpSendRequest(h->req, body, body ? body_len : 0);
    if (sr < 0) {
        if (out_req_slot) {
            pthread_mutex_lock(&g_mutex);
            *out_req_slot = -1;
            pthread_mutex_unlock(&g_mutex);
        }
        if (out_err_code) *out_err_code = sr;
        http_close(h);
        return NULL;
    }

    raise_rcvbuf_throttled();

    if (sceHttpGetStatusCode(h->req, &h->status) < 0) {
        if (out_req_slot) {
            pthread_mutex_lock(&g_mutex);
            *out_req_slot = -1;
            pthread_mutex_unlock(&g_mutex);
        }
        http_close(h);
        return NULL;
    }
    sceHttpGetAllResponseHeaders(h->req, &h->hdrs, &h->hdr_len);
    return h;
}

static HttpHandle *http_open_follow(const char *start_url, const char *method, const char *range,
                                    const char *referer, const char *auth_bearer,
                                    const char *content_type, const char *body, size_t body_len,
                                    bool insecure, char *final_url, size_t final_sz,
                                    int *out_err_code, int *out_req_slot) {
    char cur[MAX_URL_LEN];
    strncpy(cur, start_url, sizeof(cur) - 1);
    cur[sizeof(cur) - 1] = '\0';
    strip_fragment(cur);

    for (int hop = 0; hop < MAX_HOPS; hop++) {
        HttpHandle *h = http_open_once(cur, method, range, referer, auth_bearer,
                                       content_type, body, body_len, insecure,
                                       out_err_code, out_req_slot);
        if (!h) return NULL;

        if (h->status == 301 || h->status == 302 || h->status == 303 ||
            h->status == 307 || h->status == 308) {
            char loc[MAX_URL_LEN];
            bool has_loc = get_hdr(h->hdrs, h->hdr_len, "Location", loc, sizeof(loc)) && loc[0];
            if (out_req_slot) {
                pthread_mutex_lock(&g_mutex);
                *out_req_slot = -1;
                pthread_mutex_unlock(&g_mutex);
            }
            http_close(h);
            if (!has_loc) {
                if (out_err_code) *out_err_code = -2;
                return NULL;
            }
            char next[MAX_URL_LEN];
            resolve_url(cur, loc, next, sizeof(next));
            strncpy(cur, next, sizeof(cur) - 1);
            cur[sizeof(cur) - 1] = '\0';
            strip_fragment(cur);
            if (hop == 0 && auth_bearer && auth_bearer[0]) auth_bearer = NULL;
            continue;
        }
        if (final_url && final_sz > 0) {
            strncpy(final_url, cur, final_sz - 1);
            final_url[final_sz - 1] = '\0';
        }
        return h;
    }
    if (out_err_code) *out_err_code = -3;
    return NULL;
}

/* ---------- Persistent Keep-Alive helpers for Sliding-Window workers ---------- */

typedef struct {
    int tmpl;
    int conn;
} KeepConn;

static void keep_close(KeepConn *kc) {
    pthread_mutex_lock(&g_http_alloc_mtx);
    if (kc->conn >= 0) sceHttpDeleteConnection(kc->conn);
    if (kc->tmpl >= 0) sceHttpDeleteTemplate(kc->tmpl);
    pthread_mutex_unlock(&g_http_alloc_mtx);
    kc->conn = kc->tmpl = -1;
}

static bool keep_ensure(KeepConn *kc, const char *url, bool insecure, int *out_err) {
    if (kc->tmpl >= 0 && kc->conn >= 0) return true;
    keep_close(kc);
    pthread_mutex_lock(&g_http_alloc_mtx);
    kc->tmpl = sceHttpCreateTemplate(g_http_ctx_id, FLOWDL_UA, HTTP_VER_1_1, 0);
    if (kc->tmpl >= 0) {
        sceHttpSetResolveTimeOut(kc->tmpl, 15 * 1000000U);
        sceHttpSetConnectTimeOut(kc->tmpl, 20 * 1000000U);
        sceHttpSetSendTimeOut(kc->tmpl, 20 * 1000000U);
        sceHttpSetRecvTimeOut(kc->tmpl, 30 * 1000000U);
        sceHttpSetAutoRedirect(kc->tmpl, 0);
        sceHttpSetResponseHeaderMaxSize(kc->tmpl, HDR_MAX);
        if (insecure) sceHttpsSetSslCallback(kc->tmpl, ssl_accept_any, NULL);
        kc->conn = sceHttpCreateConnectionWithURL(kc->tmpl, url, 1);
    }
    pthread_mutex_unlock(&g_http_alloc_mtx);
    if (kc->tmpl < 0 || kc->conn < 0) {
        if (out_err) *out_err = (kc->tmpl < 0) ? kc->tmpl : kc->conn;
        keep_close(kc);
        return false;
    }
    return true;
}

/* ---------- Public helpers used by debrid.c and catch.c ---------- */

int engine_http_get_text(const char *url, const char *auth_bearer,
                         char *out_buf, size_t out_sz, int *out_status) {
    if (out_status) *out_status = 0;
    if (out_buf && out_sz > 0) out_buf[0] = '\0';
    int ec = 0;
    HttpHandle *h = http_open_follow(url, "GET", NULL, NULL, auth_bearer, NULL, NULL, 0,
                                     true, NULL, 0, &ec, NULL);
    if (!h) return ec ? ec : -1;
    if (out_status) *out_status = h->status;
    size_t pos = 0;
    while (pos + 1 < out_sz) {
        int n = sceHttpReadData(h->req, out_buf + pos, out_sz - 1 - pos);
        if (n <= 0) break;
        pos += (size_t)n;
    }
    out_buf[pos] = '\0';
    http_close(h);
    return 0;
}

int engine_http_post_form(const char *url, const char *auth_bearer,
                          const char *content_type, const char *body,
                          char *out_buf, size_t out_sz, int *out_status) {
    if (out_status) *out_status = 0;
    if (out_buf && out_sz > 0) out_buf[0] = '\0';
    int ec = 0;
    size_t blen = body ? strlen(body) : 0;
    HttpHandle *h = http_open_follow(url, "POST", NULL, NULL, auth_bearer, content_type, body, blen,
                                     true, NULL, 0, &ec, NULL);
    if (!h) return ec ? ec : -1;
    if (out_status) *out_status = h->status;
    size_t pos = 0;
    while (pos + 1 < out_sz) {
        int n = sceHttpReadData(h->req, out_buf + pos, out_sz - 1 - pos);
        if (n <= 0) break;
        pos += (size_t)n;
    }
    out_buf[pos] = '\0';
    http_close(h);
    return 0;
}

bool engine_probe_is_file(const char *url, const char *referer, int *out_status, int64_t *out_size) {
    if (out_status) *out_status = 0;
    if (out_size) *out_size = -1;
    char final_url[MAX_URL_LEN];
    int ec = 0;
    HttpHandle *h = http_open_follow(url, "GET", "bytes=0-0", referer, NULL, NULL, NULL, 0,
                                     true, final_url, sizeof(final_url), &ec, NULL);
    if (!h) return false;
    if (out_status) *out_status = h->status;
    if (h->status != 200 && h->status != 206) {
        http_close(h);
        return false;
    }
    char ct[128] = "", cd[512] = "", cr[128] = "", cl[64] = "";
    get_hdr(h->hdrs, h->hdr_len, "Content-Type", ct, sizeof(ct));
    get_hdr(h->hdrs, h->hdr_len, "Content-Disposition", cd, sizeof(cd));
    get_hdr(h->hdrs, h->hdr_len, "Content-Range", cr, sizeof(cr));
    get_hdr(h->hdrs, h->hdr_len, "Content-Length", cl, sizeof(cl));

    bool is_page = (strncasecmp(ct, "text/html", 9) == 0 ||
                    strncasecmp(ct, "application/xhtml", 17) == 0);
    char cd_name[MAX_NAME_LEN];
    extract_filename_from_cd(cd, cd_name, sizeof(cd_name));
    if (is_page && cd_name[0] && !strstr(cd_name, ".htm")) {
        is_page = false;
    }
    int64_t sz = -1;
    if (h->status == 206 && parse_content_range(cr, &sz)) {
        /* Exact total size from Content-Range: bytes 0-0/<TOTAL> */
    } else if (cl[0]) {
        sz = strtoll(cl, NULL, 10);
    }
    if (out_size) *out_size = sz;

    if (!is_page && h->status == 200) {
        char sniff[256];
        int sn = sceHttpReadData(h->req, sniff, sizeof(sniff) - 1);
        if (sn > 0 && looks_like_html_body(sniff, (size_t)sn)) {
            is_page = true;
        }
    }
    http_close(h);
    return !is_page;
}

/* ---------- Settings & Queue persistence ---------- */

void settings_save_locked(void) {
    char dir_esc[MAX_PATH_LEN * 2];
    json_escape(dir_esc, sizeof(dir_esc), g_settings.default_dir);

    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
        "{\n"
        "  \"default_dir\": \"%s\",\n"
        "  \"default_conns_internal\": %d,\n"
        "  \"default_conns_usb\": %d,\n"
        "  \"default_insecure\": %s,\n"
        "  \"auto_resume_on_start\": %s,\n"
        "  \"notify_toast\": %s\n"
        "}\n",
        dir_esc,
        g_settings.default_conns_internal,
        g_settings.default_conns_usb,
        g_settings.default_insecure ? "true" : "false",
        g_settings.auto_resume_on_start ? "true" : "false",
        g_settings.notify_toast ? "true" : "false");
    if (n > 0) write_file_atomic(FLOWDL_SETTINGS_FILE, buf, (size_t)n);
}

void settings_load(void) {
    strcpy(g_settings.default_dir, "/data/downloads");
    g_settings.default_conns_internal = 16;
    g_settings.default_conns_usb = 8;
    g_settings.default_insecure = true;
    g_settings.auto_resume_on_start = false;
    g_settings.notify_toast = true;

    size_t len = 0;
    char *raw = read_file_alloc(FLOWDL_SETTINGS_FILE, &len);
    if (!raw) return;

    char dir[MAX_PATH_LEN];
    if (json_get_string(raw, "default_dir", dir, sizeof(dir)) == 0 && dir[0]) {
        strncpy(g_settings.default_dir, dir, sizeof(g_settings.default_dir) - 1);
    }
    int ci = json_get_int(raw, "default_conns_internal", 16);
    int cu = json_get_int(raw, "default_conns_usb", 8);
    g_settings.default_conns_internal = (ci < 1) ? 1 : (ci > MAX_CONNS ? MAX_CONNS : ci);
    g_settings.default_conns_usb = (cu < 1) ? 1 : (cu > MAX_CONNS ? MAX_CONNS : cu);
    g_settings.default_insecure = json_get_bool(raw, "default_insecure", true);
    g_settings.auto_resume_on_start = json_get_bool(raw, "auto_resume_on_start", false);
    g_settings.notify_toast = json_get_bool(raw, "notify_toast", true);
    free(raw);
}

static void seg_state_path(int id, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s/seg_%d.bin", FLOWDL_DATA_DIR, id);
}

static void init_item_reqs(DownloadItem *it) {
    it->active_req_id = -1;
    for (int i = 0; i < MAX_CONNS; i++) it->worker_reqs[i] = -1;
}

typedef struct {
    char    magic[8];     /* "FWDLWIN1" */
    int64_t total_size;
    int64_t written_bytes;
} WinState;

static int win_state_load(int id, int64_t total_size, int64_t *written_out) {
    char p[MAX_PATH_LEN];
    seg_state_path(id, p, sizeof(p));
    int fd = open(p, O_RDONLY);
    if (fd < 0) return -1;
    WinState ws;
    ssize_t n = read(fd, &ws, sizeof(ws));
    close(fd);
    if (n != (ssize_t)sizeof(ws)) return -1;
    if (memcmp(ws.magic, "FWDLWIN1", 8) != 0) return -1;
    if (ws.total_size != total_size || ws.written_bytes < 0 || ws.written_bytes > total_size) return -1;
    /* Align down to chunk boundary for clean resume */
    *written_out = (ws.written_bytes / WIN_CHUNK_SIZE) * WIN_CHUNK_SIZE;
    return 0;
}

static void win_state_save(int id, int64_t total_size, int64_t written_bytes) {
    char p[MAX_PATH_LEN];
    seg_state_path(id, p, sizeof(p));
    WinState ws;
    memcpy(ws.magic, "FWDLWIN1", 8);
    ws.total_size = total_size;
    ws.written_bytes = written_bytes;
    write_file_atomic(p, (const char *)&ws, sizeof(ws));
}

static void win_state_rm(int id) {
    char p[MAX_PATH_LEN];
    seg_state_path(id, p, sizeof(p));
    unlink(p);
}

void queue_save_locked(void) {
    size_t cap = 65536;
    char *buf = (char *)malloc(cap);
    if (!buf) return;
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos, "{\"next_id\":%d,\"downloads\":[", g_next_id);
    for (int i = 0; i < g_item_count; i++) {
        DownloadItem *it = &g_items[i];
        char *u = (char *)malloc(MAX_URL_LEN * 2);
        char *ru = (char *)malloc(MAX_URL_LEN * 2);
        char *d = (char *)malloc(MAX_PATH_LEN * 2);
        char *nm = (char *)malloc(MAX_NAME_LEN * 2);
        char *ref = (char *)malloc(MAX_REFERER_LEN * 2);
        char *err = (char *)malloc(MAX_ERR_LEN * 2);
        char *entry = (char *)malloc(16384);
        if (!u || !ru || !d || !nm || !ref || !err || !entry) {
            free(u); free(ru); free(d); free(nm); free(ref); free(err); free(entry);
            break;
        }
        json_escape(u, MAX_URL_LEN * 2, it->url);
        json_escape(ru, MAX_URL_LEN * 2, it->resolved_url);
        json_escape(d, MAX_PATH_LEN * 2, it->dir);
        json_escape(nm, MAX_NAME_LEN * 2, it->name);
        json_escape(ref, MAX_REFERER_LEN * 2, it->referer);
        json_escape(err, MAX_ERR_LEN * 2, it->error);

        const char *st = state_to_str(it->state);
        if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) st = "paused";

        int elen = snprintf(entry, 16384,
            "%s{\"id\":%d,\"url\":\"%s\",\"resolved_url\":\"%s\",\"dir\":\"%s\",\"name\":\"%s\","
            "\"referer\":\"%s\",\"error\":\"%s\",\"content_type\":\"\",\"etag\":\"\","
            "\"conns\":%d,\"insecure\":%s,\"is_usb\":%s,\"accept_ranges\":%s,"
            "\"state\":\"%s\",\"total_size\":%lld,\"downloaded\":%lld,"
            "\"created_at\":%lld,\"updated_at\":%lld}",
            i > 0 ? "," : "", it->id, u, ru, d, nm, ref, err,
            it->requested_conns,
            it->insecure ? "true" : "false",
            it->is_usb ? "true" : "false",
            it->accept_ranges ? "true" : "false",
            st, (long long)it->total_size, (long long)it->downloaded,
            (long long)it->created_at, (long long)it->updated_at);
        if (pos + (size_t)elen + 64 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) {
                free(u); free(ru); free(d); free(nm); free(ref); free(err); free(entry);
                break;
            }
            buf = nb;
        }
        memcpy(buf + pos, entry, (size_t)elen);
        pos += (size_t)elen;
        free(u); free(ru); free(d); free(nm); free(ref); free(err); free(entry);
    }
    pos += (size_t)snprintf(buf + pos, cap - pos, "]}");
    write_file_atomic(FLOWDL_QUEUE_FILE, buf, pos);
    free(buf);
}

void queue_load(void) {
    size_t len = 0;
    char *raw = read_file_alloc(FLOWDL_QUEUE_FILE, &len);
    if (!raw) return;

    pthread_mutex_lock(&g_mutex);
    g_next_id = json_get_int(raw, "next_id", 1);
    if (g_next_id < 1) g_next_id = 1;
    const char *arr = strstr(raw, "\"downloads\"");
    if (arr) arr = strchr(arr, '[');
    if (arr) {
        const char *p = arr + 1;
        while (*p && g_item_count < MAX_DOWNLOADS) {
            const char *obj = strchr(p, '{');
            if (!obj) break;
            int depth = 0;
            const char *end = obj;
            while (*end) {
                if (*end == '"') {
                    end++;
                    while (*end && *end != '"') {
                        if (*end == '\\' && end[1]) end++;
                        end++;
                    }
                    if (*end) end++;
                    continue;
                }
                if (*end == '{') depth++;
                else if (*end == '}') {
                    depth--;
                    if (depth == 0) break;
                }
                end++;
            }
            if (!*end) break;
            size_t olen = (size_t)(end - obj + 1);
            char *chunk = (char *)malloc(olen + 1);
            if (!chunk) break;
            memcpy(chunk, obj, olen);
            chunk[olen] = '\0';

            DownloadItem *it = &g_items[g_item_count];
            memset(it, 0, sizeof(*it));
            init_item_reqs(it);
            it->id = json_get_int(chunk, "id", g_next_id++);
            json_get_string(chunk, "url", it->url, sizeof(it->url));
            json_get_string(chunk, "resolved_url", it->resolved_url, sizeof(it->resolved_url));
            json_get_string(chunk, "dir", it->dir, sizeof(it->dir));
            json_get_string(chunk, "name", it->name, sizeof(it->name));
            json_get_string(chunk, "referer", it->referer, sizeof(it->referer));
            json_get_string(chunk, "error", it->error, sizeof(it->error));
            it->requested_conns = json_get_int(chunk, "conns", 0);
            it->insecure = json_get_bool(chunk, "insecure", true);
            it->is_usb = is_usb_path(it->dir);
            it->accept_ranges = json_get_bool(chunk, "accept_ranges", false);
            it->total_size = json_get_int64(chunk, "total_size", -1);
            it->downloaded = json_get_int64(chunk, "downloaded", 0);
            it->created_at = json_get_int64(chunk, "created_at", now_epoch_sec());
            it->updated_at = json_get_int64(chunk, "updated_at", now_epoch_sec());
            char st_str[32] = "paused";
            json_get_string(chunk, "state", st_str, sizeof(st_str));
            it->state = str_to_state(st_str);
            if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) {
                it->state = g_settings.auto_resume_on_start ? DL_STATE_QUEUED : DL_STATE_PAUSED;
            }
            if (it->id >= g_next_id) g_next_id = it->id + 1;
            if (it->url[0]) g_item_count++;
            free(chunk);
            p = end + 1;
        }
    }
    pthread_mutex_unlock(&g_mutex);
    free(raw);
    log_msg("queue", "loaded %d item(s)", g_item_count);
}

static int find_idx(int id) {
    for (int i = 0; i < g_item_count; i++) {
        if (g_items[i].id == id) return i;
    }
    return -1;
}

static void abort_reqs(const int *reqs, int count) {
    for (int i = 0; i < count; i++) {
        if (reqs[i] >= 0) sceHttpAbortRequest(reqs[i]);
    }
}

int engine_add_download(const char *url, const char *dir, const char *name,
                        const char *referer, int conns, bool insecure) {
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) return -1;
    pthread_mutex_lock(&g_mutex);
    if (g_item_count >= MAX_DOWNLOADS) {
        pthread_mutex_unlock(&g_mutex);
        return -2;
    }
    DownloadItem *it = &g_items[g_item_count++];
    memset(it, 0, sizeof(*it));
    init_item_reqs(it);
    it->id = g_next_id++;
    strncpy(it->url, url, sizeof(it->url) - 1);
    strncpy(it->dir, (dir && dir[0]) ? dir : g_settings.default_dir, sizeof(it->dir) - 1);
    it->is_usb = is_usb_path(it->dir);
    if (name && name[0]) {
        strncpy(it->name, name, sizeof(it->name) - 1);
        sanitize_filename(it->name);
    } else {
        extract_filename_from_url(url, it->name, sizeof(it->name));
        if (!it->name[0]) snprintf(it->name, sizeof(it->name), "flowdl_%d.bin", it->id);
    }
    if (referer && referer[0]) strncpy(it->referer, referer, sizeof(it->referer) - 1);
    it->requested_conns = (conns < 0) ? 0 : (conns > MAX_CONNS ? MAX_CONNS : conns);
    it->insecure = insecure;
    it->state = DL_STATE_QUEUED;
    it->total_size = -1;
    it->created_at = it->updated_at = now_epoch_sec();
    int id = it->id;
    queue_save_locked();
    pthread_mutex_unlock(&g_mutex);
    log_msg("queue", "added #%d -> %s/%s (conns=%d, usb=%d)", id, it->dir, it->name, it->requested_conns, it->is_usb ? 1 : 0);
    return id;
}

int engine_pause_download(int id) {
    int reqs[MAX_CONNS + 1];
    int rcnt = 0;
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(id);
    if (idx < 0) { pthread_mutex_unlock(&g_mutex); return -1; }
    DownloadItem *it = &g_items[idx];
    if (it->state == DL_STATE_QUEUED) {
        it->state = DL_STATE_PAUSED;
        it->speed_bps = 0;
        it->active_conns = 0;
        queue_save_locked();
        pthread_mutex_unlock(&g_mutex);
        return 0;
    }
    if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) {
        it->pause_req = 1;
        if (it->active_req_id >= 0) reqs[rcnt++] = it->active_req_id;
        for (int i = 0; i < MAX_CONNS; i++) {
            if (it->worker_reqs[i] >= 0) reqs[rcnt++] = it->worker_reqs[i];
        }
        pthread_mutex_unlock(&g_mutex);
        abort_reqs(reqs, rcnt);
        log_msg("dl", "#%d pause requested (%d req(s) aborted)", id, rcnt);
        return 0;
    }
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

int engine_resume_download(int id) {
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(id);
    if (idx < 0) { pthread_mutex_unlock(&g_mutex); return -1; }
    DownloadItem *it = &g_items[idx];
    if (it->state == DL_STATE_PAUSED || it->state == DL_STATE_ERROR || it->state == DL_STATE_CANCELLED) {
        it->state = DL_STATE_QUEUED;
        it->pause_req = 0;
        it->cancel_req = 0;
        it->error[0] = '\0';
        it->updated_at = now_epoch_sec();
        queue_save_locked();
        log_msg("dl", "#%d resumed/queued", id);
    }
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

int engine_retry_download(int id) { return engine_resume_download(id); }

int engine_replace_url(int id, const char *new_url) {
    if (!new_url || (strncmp(new_url, "http://", 7) != 0 && strncmp(new_url, "https://", 8) != 0)) return -1;
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(id);
    if (idx < 0) { pthread_mutex_unlock(&g_mutex); return -1; }
    DownloadItem *it = &g_items[idx];
    strncpy(it->url, new_url, sizeof(it->url) - 1);
    it->resolved_url[0] = '\0';
    it->error[0] = '\0';
    it->downloaded = 0;
    it->total_size = -1;
    it->pause_req = it->cancel_req = 0;
    it->state = DL_STATE_QUEUED;
    it->updated_at = now_epoch_sec();
    extract_filename_from_url(new_url, it->name, sizeof(it->name));
    if (!it->name[0]) snprintf(it->name, sizeof(it->name), "flowdl_%d.bin", it->id);
    win_state_rm(id);
    queue_save_locked();
    pthread_mutex_unlock(&g_mutex);
    log_msg("dl", "#%d URL replaced -> %s", id, it->name);
    return 0;
}

int engine_delete_download(int id, bool delete_file) {
    int reqs[MAX_CONNS + 1];
    int rcnt = 0;
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(id);
    if (idx < 0) { pthread_mutex_unlock(&g_mutex); return -1; }
    DownloadItem *it = &g_items[idx];
    if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) {
        it->cancel_req = 1;
        it->delete_file_req = delete_file ? 1 : 0;
        if (it->active_req_id >= 0) reqs[rcnt++] = it->active_req_id;
        for (int i = 0; i < MAX_CONNS; i++) {
            if (it->worker_reqs[i] >= 0) reqs[rcnt++] = it->worker_reqs[i];
        }
        pthread_mutex_unlock(&g_mutex);
        abort_reqs(reqs, rcnt);
        log_msg("dl", "#%d cancel requested (%d req(s) aborted)", id, rcnt);
        return 0;
    }
    char path[MAX_PATH_LEN + MAX_NAME_LEN + 8];
    char part[MAX_PATH_LEN + MAX_NAME_LEN + 16];
    snprintf(path, sizeof(path), "%s/%s", it->dir, it->name);
    snprintf(part, sizeof(part), "%s.flowpart", path);
    win_state_rm(id);
    if (delete_file) {
        unlink(part);
        if (it->state != DL_STATE_DONE) unlink(path);
    }
    for (int i = idx; i < g_item_count - 1; i++) g_items[i] = g_items[i + 1];
    g_item_count--;
    queue_save_locked();
    pthread_mutex_unlock(&g_mutex);
    log_msg("dl", "#%d removed from queue", id);
    return 0;
}

/* ============================================================================
 * Sequential Sliding-Window Download Context
 * ============================================================================ */

enum { WS_EMPTY = 0, WS_LOADING = 1, WS_READY = 2 };

typedef struct {
    int            state;
    int64_t        chunk_idx;
    size_t         len;
    unsigned char *buf;
} WinSlot;

typedef struct {
    int             dl_id;
    int             fd;
    bool            insecure;
    bool            ranges;
    char            url[MAX_URL_LEN];
    char            referer[MAX_REFERER_LEN];

    int64_t         total_size;
    int64_t         total_chunks;
    int             win_slots;
    int64_t         next_write_chunk;
    int64_t         next_assign_chunk;
    int64_t         written_bytes;
    int64_t         recv_bytes;
    int64_t         retry_queue[MAX_CONNS];
    int             retry_count;
    int             chunk_fails[MAX_CONNS];
    WinSlot         slots[MAX_CONNS];

    pthread_mutex_t mtx;
    volatile int    running;
    volatile int    any_err;
    volatile int    stop_flag;
    char            err[MAX_ERR_LEN];
} WinCtx;

typedef struct {
    WinCtx *ctx;
    int     wi;
} WArg;

static bool check_item_stop(int dl_id) {
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(dl_id);
    bool stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
    pthread_mutex_unlock(&g_mutex);
    return stop;
}

static void set_worker_req(int dl_id, int wi, int req_id) {
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(dl_id);
    if (idx >= 0) g_items[idx].worker_reqs[wi] = req_id;
    pthread_mutex_unlock(&g_mutex);
}

static int64_t win_claim_chunk(WinCtx *ctx) {
    pthread_mutex_lock(&ctx->mtx);
    /* Retry any failed chunk first so the window never stalls */
    if (ctx->retry_count > 0) {
        int64_t best_c = ctx->retry_queue[0];
        int best_i = 0;
        for (int i = 1; i < ctx->retry_count; i++) {
            if (ctx->retry_queue[i] < best_c) {
                best_c = ctx->retry_queue[i];
                best_i = i;
            }
        }
        ctx->retry_queue[best_i] = ctx->retry_queue[--ctx->retry_count];
        int si = (int)(best_c % ctx->win_slots);
        ctx->slots[si].state = WS_LOADING;
        ctx->slots[si].chunk_idx = best_c;
        ctx->slots[si].len = 0;
        pthread_mutex_unlock(&ctx->mtx);
        return best_c;
    }
    int64_t c = ctx->next_assign_chunk;
    if (c < ctx->total_chunks && (c - ctx->next_write_chunk) < ctx->win_slots) {
        int si = (int)(c % ctx->win_slots);
        if (ctx->slots[si].state == WS_EMPTY) {
            ctx->next_assign_chunk++;
            ctx->slots[si].state = WS_LOADING;
            ctx->slots[si].chunk_idx = c;
            ctx->slots[si].len = 0;
            pthread_mutex_unlock(&ctx->mtx);
            return c;
        }
    }
    int64_t rc = (ctx->next_assign_chunk >= ctx->total_chunks) ? -2 : -1;
    pthread_mutex_unlock(&ctx->mtx);
    return rc;
}

static void win_release_chunk_failed(WinCtx *ctx, int64_t chunk_idx, size_t partial_got, int wi, const char *reason) {
    pthread_mutex_lock(&ctx->mtx);
    if (partial_got > 0) {
        ctx->recv_bytes -= (int64_t)partial_got;
        if (ctx->recv_bytes < ctx->written_bytes) ctx->recv_bytes = ctx->written_bytes;
    }
    int si = (int)(chunk_idx % ctx->win_slots);
    ctx->slots[si].state = WS_EMPTY;
    ctx->slots[si].len = 0;
    if (ctx->retry_count < MAX_CONNS) ctx->retry_queue[ctx->retry_count++] = chunk_idx;
    if (ctx->chunk_fails[wi] >= MAX_CHUNK_FAILS && !ctx->any_err) {
        ctx->any_err = 1;
        ctx->stop_flag = 1;
        snprintf(ctx->err, sizeof(ctx->err), "%s", reason);
    }
    pthread_mutex_unlock(&ctx->mtx);
}

static void win_mark_chunk_ready(WinCtx *ctx, int64_t chunk_idx, size_t len) {
    pthread_mutex_lock(&ctx->mtx);
    int si = (int)(chunk_idx % ctx->win_slots);
    ctx->slots[si].len = len;
    ctx->slots[si].state = WS_READY;
    pthread_mutex_unlock(&ctx->mtx);
}

static bool write_sequential(int fd, const unsigned char *buf, size_t len, int *err_out) {
    size_t w = 0;
    while (w < len) {
        ssize_t n = write(fd, buf + w, len - w);
        if (n <= 0) {
            if (err_out) *err_out = errno;
            return false;
        }
        w += (size_t)n;
    }
    return true;
}

static int win_flush_ready(WinCtx *ctx) {
    int flushed = 0;
    for (;;) {
        unsigned char *buf = NULL;
        size_t len = 0;
        int64_t cidx = 0;
        pthread_mutex_lock(&ctx->mtx);
        if (ctx->next_write_chunk < ctx->total_chunks) {
            int si = (int)(ctx->next_write_chunk % ctx->win_slots);
            if (ctx->slots[si].state == WS_READY && ctx->slots[si].chunk_idx == ctx->next_write_chunk) {
                buf = ctx->slots[si].buf;
                len = ctx->slots[si].len;
                cidx = ctx->next_write_chunk;
            }
        }
        pthread_mutex_unlock(&ctx->mtx);
        if (!buf) break;

        int werr = 0;
        if (!write_sequential(ctx->fd, buf, len, &werr)) {
            pthread_mutex_lock(&ctx->mtx);
            if (!ctx->any_err) {
                ctx->any_err = 1;
                ctx->stop_flag = 1;
                snprintf(ctx->err, sizeof(ctx->err), "Erro ao gravar no disco (errno %d).", werr);
            }
            pthread_mutex_unlock(&ctx->mtx);
            break;
        }
        pthread_mutex_lock(&ctx->mtx);
        int si = (int)(cidx % ctx->win_slots);
        ctx->slots[si].state = WS_EMPTY;
        ctx->slots[si].len = 0;
        ctx->next_write_chunk++;
        ctx->written_bytes += (int64_t)len;
        if (ctx->recv_bytes < ctx->written_bytes) ctx->recv_bytes = ctx->written_bytes;
        pthread_mutex_unlock(&ctx->mtx);
        flushed++;
    }
    return flushed;
}

static void *win_worker(void *arg) {
    WArg *wa = (WArg *)arg;
    WinCtx *ctx = wa->ctx;
    int wi = wa->wi;
    free(wa);

    KeepConn kc = { .tmpl = -1, .conn = -1 };
    int fails = 0;

    while (g_running && !ctx->stop_flag && !ctx->any_err && !check_item_stop(ctx->dl_id)) {
        int64_t cidx = win_claim_chunk(ctx);
        if (cidx == -2) break;          /* all chunks assigned & done */
        if (cidx == -1) {               /* window full: wait for sequential disk drain */
            usleep(40 * 1000);
            continue;
        }

        int64_t start = cidx * WIN_CHUNK_SIZE;
        int64_t end = start + WIN_CHUNK_SIZE - 1;
        if (end >= ctx->total_size) end = ctx->total_size - 1;
        size_t need = (size_t)(end - start + 1);
        int si = (int)(cidx % ctx->win_slots);
        unsigned char *buf = ctx->slots[si].buf;

        int ec = 0;
        if (!keep_ensure(&kc, ctx->url, ctx->insecure, &ec)) {
            fails++;
            ctx->chunk_fails[wi] = fails;
            char em[128];
            snprintf(em, sizeof(em), "Conexao %d falhou ao abrir socket (0x%08x).", wi + 1, (unsigned)ec);
            win_release_chunk_failed(ctx, cidx, 0, wi, em);
            usleep(500 * 1000);
            continue;
        }

        int req = -1;
        pthread_mutex_lock(&g_http_alloc_mtx);
        req = sceHttpCreateRequestWithURL2(kc.conn, "GET", ctx->url, 0);
        pthread_mutex_unlock(&g_http_alloc_mtx);
        if (req < 0) {
            keep_close(&kc);
            fails++;
            ctx->chunk_fails[wi] = fails;
            char em[128];
            snprintf(em, sizeof(em), "Conexao %d falhou ao criar request (0x%08x).", wi + 1, (unsigned)req);
            win_release_chunk_failed(ctx, cidx, 0, wi, em);
            usleep(400 * 1000);
            continue;
        }

        char range[96];
        snprintf(range, sizeof(range), "bytes=%lld-%lld", (long long)start, (long long)end);
        sceHttpAddRequestHeader(req, "Range", range, HEADER_OVERWRITE);
        if (ctx->referer[0]) sceHttpAddRequestHeader(req, "Referer", ctx->referer, HEADER_OVERWRITE);
        sceHttpAddRequestHeader(req, "Accept", "*/*", HEADER_OVERWRITE);

        set_worker_req(ctx->dl_id, wi, req);
        int sr = sceHttpSendRequest(req, NULL, 0);
        int status = 0;
        if (sr >= 0) {
            raise_rcvbuf_throttled();
            if (sceHttpGetStatusCode(req, &status) < 0) status = 0;
        }

        if (sr < 0 || status != 206) {
            set_worker_req(ctx->dl_id, wi, -1);
            pthread_mutex_lock(&g_http_alloc_mtx);
            sceHttpDeleteRequest(req);
            pthread_mutex_unlock(&g_http_alloc_mtx);
            keep_close(&kc);

            if (!g_running || ctx->stop_flag || check_item_stop(ctx->dl_id)) {
                win_release_chunk_failed(ctx, cidx, 0, wi, "");
                break;
            }
            /* Server rate-limiting (403/429/503/509): gracefully retire extra worker if others are alive */
            if (status == 403 || status == 429 || status == 503 || status == 509) {
                int alive_others = 0;
                pthread_mutex_lock(&ctx->mtx);
                alive_others = ctx->running - 1;
                pthread_mutex_unlock(&ctx->mtx);
                if (alive_others >= 1) {
                    log_msg("dl", "#%d worker %d retired gracefully (HTTP %d), %d remaining",
                            ctx->dl_id, wi + 1, status, alive_others);
                    win_release_chunk_failed(ctx, cidx, 0, wi, "");
                    break;
                }
            }
            fails++;
            ctx->chunk_fails[wi] = fails;
            char em[160];
            snprintf(em, sizeof(em), "Conexao %d falhou (HTTP %d, rc=0x%08x).", wi + 1, status, (unsigned)sr);
            if (fails == 1 || fails == MAX_CHUNK_FAILS) log_msg("dl", "#%d %s", ctx->dl_id, em);
            win_release_chunk_failed(ctx, cidx, 0, wi, em);
            usleep(600 * 1000);
            continue;
        }

        size_t fill = 0;
        while (fill < need && g_running && !ctx->stop_flag && !ctx->any_err && !check_item_stop(ctx->dl_id)) {
            size_t room = need - fill;
            if (room > 131072) room = 131072; /* 128 KB reads for smooth live progress */
            int n = sceHttpReadData(req, buf + fill, room);
            if (n > 0) {
                fill += (size_t)n;
                pthread_mutex_lock(&ctx->mtx);
                ctx->recv_bytes += (int64_t)n;
                pthread_mutex_unlock(&ctx->mtx);
            } else {
                break;
            }
        }

        set_worker_req(ctx->dl_id, wi, -1);
        pthread_mutex_lock(&g_http_alloc_mtx);
        sceHttpDeleteRequest(req);
        pthread_mutex_unlock(&g_http_alloc_mtx);

        if (fill == need) {
            fails = 0;
            ctx->chunk_fails[wi] = 0;
            win_mark_chunk_ready(ctx, cidx, fill);
        } else {
            keep_close(&kc);
            if (!g_running || ctx->stop_flag || check_item_stop(ctx->dl_id)) {
                win_release_chunk_failed(ctx, cidx, fill, wi, "");
                break;
            }
            fails++;
            ctx->chunk_fails[wi] = fails;
            char em[160];
            snprintf(em, sizeof(em), "Conexao %d interrompida (%zu/%zu bytes).", wi + 1, fill, need);
            win_release_chunk_failed(ctx, cidx, fill, wi, em);
            usleep(400 * 1000);
        }
    }

    keep_close(&kc);
    pthread_mutex_lock(&ctx->mtx);
    ctx->running--;
    pthread_mutex_unlock(&ctx->mtx);
    return NULL;
}

static void fail_item(int id, const char *msg) {
    char nm[MAX_NAME_LEN] = "";
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(id);
    if (idx >= 0) {
        g_items[idx].state = DL_STATE_ERROR;
        g_items[idx].speed_bps = 0;
        g_items[idx].active_conns = 0;
        init_item_reqs(&g_items[idx]);
        strncpy(g_items[idx].error, msg, sizeof(g_items[idx].error) - 1);
        strncpy(nm, g_items[idx].name, sizeof(nm) - 1);
        g_items[idx].updated_at = now_epoch_sec();
        queue_save_locked();
    }
    pthread_mutex_unlock(&g_mutex);
    if (nm[0]) ps5_notify("FlowDL: erro no download", nm);
    log_msg("dl", "#%d ERROR: %s", id, msg);
}

static void run_single_stream(int id, const char *url, const char *referer, bool insecure,
                              int64_t total_size, const char *part_path, const char *final_path,
                              const char *name) {
    int fd = open(part_path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        char em[160];
        snprintf(em, sizeof(em), "Erro ao criar arquivo (errno %d).", errno);
        fail_item(id, em);
        return;
    }
    unsigned char *buf = (unsigned char *)malloc(STREAM_BUF_SIZE);
    if (!buf) {
        close(fd);
        fail_item(id, "Sem memoria.");
        return;
    }
    int ec = 0;
    int req_slot = -1;
    HttpHandle *h = http_open_follow(url, "GET", NULL, referer, NULL, NULL, NULL, 0,
                                     insecure, NULL, 0, &ec, &req_slot);
    if (!h || (h->status != 200 && h->status != 206)) {
        if (h) http_close(h);
        close(fd);
        free(buf);
        char em[160];
        snprintf(em, sizeof(em), "Erro HTTP %d (0x%08x).", h ? h->status : 0, (unsigned)ec);
        fail_item(id, em);
        return;
    }
    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(id);
    if (idx >= 0) {
        g_items[idx].active_req_id = h->req;
        g_items[idx].active_conns = 1;
        g_items[idx].state = DL_STATE_DOWNLOADING;
    }
    pthread_mutex_unlock(&g_mutex);

    size_t fill = 0;
    int64_t got_total = 0, prev_b = 0;
    uint64_t t_spd = now_mono_ms();
    int werr = 0;
    bool write_ok = true;

    while (g_running && !check_item_stop(id)) {
        size_t room = STREAM_BUF_SIZE - fill;
        if (room > 131072) room = 131072;
        int n = sceHttpReadData(h->req, buf + fill, room);
        if (n > 0) {
            fill += (size_t)n;
            got_total += (int64_t)n;
        }
        if (fill == STREAM_BUF_SIZE || n <= 0) {
            if (fill > 0) {
                if (!write_sequential(fd, buf, fill, &werr)) { write_ok = false; break; }
                fill = 0;
            }
            if (n <= 0) break;
        }
        uint64_t now = now_mono_ms();
        if (now - t_spd >= 500) {
            double dt = (double)(now - t_spd) / 1000.0;
            pthread_mutex_lock(&g_mutex);
            idx = find_idx(id);
            if (idx >= 0) {
                g_items[idx].downloaded = got_total;
                g_items[idx].speed_bps = dt > 0 ? (double)(got_total - prev_b) / dt : 0.0;
            }
            pthread_mutex_unlock(&g_mutex);
            prev_b = got_total;
            t_spd = now;
        }
    }

    http_close(h);
    fsync(fd);
    close(fd);
    free(buf);

    pthread_mutex_lock(&g_mutex);
    idx = find_idx(id);
    if (idx >= 0) {
        DownloadItem *d = &g_items[idx];
        init_item_reqs(d);
        d->active_conns = 0;
        d->speed_bps = 0;
        d->downloaded = got_total;
        d->updated_at = now_epoch_sec();
        if (d->cancel_req) {
            if (d->delete_file_req) unlink(part_path);
            for (int i = idx; i < g_item_count - 1; i++) g_items[i] = g_items[i + 1];
            g_item_count--;
            queue_save_locked();
        } else if (d->pause_req || !g_running) {
            d->state = DL_STATE_PAUSED;
            d->pause_req = 0;
            queue_save_locked();
        } else if (!write_ok) {
            d->state = DL_STATE_ERROR;
            snprintf(d->error, sizeof(d->error), "Erro ao gravar no disco (errno %d).", werr);
            queue_save_locked();
        } else if (total_size < 0 || got_total >= total_size) {
            if (rename(part_path, final_path) == 0) {
                d->state = DL_STATE_DONE;
                if (d->total_size < 0) d->total_size = got_total;
                queue_save_locked();
                ps5_notify("FlowDL: concluido", name);
                log_msg("dl", "#%d DONE (single) -> %s (%lld bytes)", id, final_path, (long long)got_total);
            } else {
                d->state = DL_STATE_ERROR;
                snprintf(d->error, sizeof(d->error), "Falha ao renomear arquivo (errno %d).", errno);
                queue_save_locked();
            }
        } else {
            d->state = DL_STATE_ERROR;
            snprintf(d->error, sizeof(d->error), "Download incompleto (%lld / %lld bytes).",
                     (long long)got_total, (long long)total_size);
            queue_save_locked();
        }
    }
    pthread_mutex_unlock(&g_mutex);
}

static void run_download(int id) {
    char url[MAX_URL_LEN], final_url[MAX_URL_LEN], dir[MAX_PATH_LEN], name[MAX_NAME_LEN], referer[MAX_REFERER_LEN];
    bool insecure = true;
    int req_conns = 0, def_int = 16, def_usb = 8;

    pthread_mutex_lock(&g_mutex);
    int idx = find_idx(id);
    if (idx < 0) { pthread_mutex_unlock(&g_mutex); return; }
    DownloadItem *it = &g_items[idx];
    it->state = DL_STATE_PROBING;
    it->pause_req = it->cancel_req = 0;
    it->error[0] = '\0';
    it->is_usb = is_usb_path(it->dir);
    strncpy(url, it->resolved_url[0] ? it->resolved_url : it->url, sizeof(url) - 1);
    url[sizeof(url) - 1] = '\0';
    strncpy(dir, it->dir, sizeof(dir) - 1);
    strncpy(name, it->name, sizeof(name) - 1);
    strncpy(referer, it->referer, sizeof(referer) - 1);
    insecure = it->insecure || g_settings.default_insecure;
    req_conns = it->requested_conns;
    def_int = g_settings.default_conns_internal;
    def_usb = g_settings.default_conns_usb;
    pthread_mutex_unlock(&g_mutex);

    strip_fragment(url);
    ensure_dir_recursive(dir);

    log_msg("probe", "#%d -> %s", id, url);
    int ec = 0;
    HttpHandle *ph = http_open_follow(url, "GET", "bytes=0-0", referer, NULL, NULL, NULL, 0,
                                      insecure, final_url, sizeof(final_url), &ec, NULL);
    if (!ph) {
        char em[192];
        snprintf(em, sizeof(em), "Erro de rede/SSL ao consultar link (0x%08x).", (unsigned)ec);
        fail_item(id, em);
        return;
    }
    if (ph->status != 200 && ph->status != 206) {
        char em[128];
        snprintf(em, sizeof(em), "Servidor respondeu HTTP %d.", ph->status);
        http_close(ph);
        fail_item(id, em);
        return;
    }

    char ct[128] = "", cd[512] = "", cr[128] = "", cl[64] = "", etag[128] = "";
    get_hdr(ph->hdrs, ph->hdr_len, "Content-Type", ct, sizeof(ct));
    get_hdr(ph->hdrs, ph->hdr_len, "Content-Disposition", cd, sizeof(cd));
    get_hdr(ph->hdrs, ph->hdr_len, "Content-Range", cr, sizeof(cr));
    get_hdr(ph->hdrs, ph->hdr_len, "Content-Length", cl, sizeof(cl));
    get_hdr(ph->hdrs, ph->hdr_len, "ETag", etag, sizeof(etag));

    bool is_page = (strncasecmp(ct, "text/html", 9) == 0 ||
                    strncasecmp(ct, "application/xhtml", 17) == 0);
    char cd_name[MAX_NAME_LEN];
    extract_filename_from_cd(cd, cd_name, sizeof(cd_name));
    if (is_page && cd_name[0] && !strstr(cd_name, ".htm")) is_page = false;
    if (!is_page && ph->status == 200) {
        char sniff[256];
        int sn = sceHttpReadData(ph->req, sniff, sizeof(sniff) - 1);
        if (sn > 0 && looks_like_html_body(sniff, (size_t)sn)) is_page = true;
    }

    int64_t total_size = -1;
    bool ranges = (ph->status == 206 && parse_content_range(cr, &total_size));
    if (!ranges && cl[0]) total_size = strtoll(cl, NULL, 10);
    log_msg("probe", "#%d HTTP %d size=%lld ranges=%s ct=%s",
            id, ph->status, (long long)total_size, ranges ? "yes" : "no", ct);
    http_close(ph);

    if (is_page) {
        fail_item(id, "Pagina HTML detectada — abrindo navegador do PS5 para capturar o link direto.");
        catch_start(id, url);
        return;
    }

    if (cd_name[0] && (strncmp(name, "flowdl_", 7) == 0 || strchr(name, '.') == NULL)) {
        strncpy(name, cd_name, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
    }

    int64_t disk_free = 0;
    if (total_size > 0 && get_disk_space(dir, NULL, &disk_free) == 0 && total_size > disk_free) {
        char em[192];
        snprintf(em, sizeof(em), "Espaco insuficiente em %s (precisa %.2f GB, livre %.2f GB).",
                 dir, (double)total_size / (1024.0 * 1024.0 * 1024.0),
                 (double)disk_free / (1024.0 * 1024.0 * 1024.0));
        fail_item(id, em);
        return;
    }

    char final_path[MAX_PATH_LEN + MAX_NAME_LEN + 8];
    char part_path[MAX_PATH_LEN + MAX_NAME_LEN + 16];
    snprintf(final_path, sizeof(final_path), "%s/%s", dir, name);
    snprintf(part_path, sizeof(part_path), "%s.flowpart", final_path);

    int target = req_conns > 0 ? req_conns : (is_usb_path(dir) ? def_usb : def_int);
    if (target < 1) target = 1;
    if (target > MAX_CONNS) target = MAX_CONNS;

    if (!ranges || total_size < MIN_MULTI_BYTES) {
        pthread_mutex_lock(&g_mutex);
        idx = find_idx(id);
        if (idx >= 0) {
            strncpy(g_items[idx].resolved_url, final_url[0] ? final_url : url, sizeof(g_items[idx].resolved_url) - 1);
            strncpy(g_items[idx].name, name, sizeof(g_items[idx].name) - 1);
            g_items[idx].total_size = total_size;
            g_items[idx].accept_ranges = false;
            g_items[idx].state = DL_STATE_DOWNLOADING;
            queue_save_locked();
        }
        pthread_mutex_unlock(&g_mutex);
        ps5_notify("FlowDL: baixando", name);
        log_msg("dl", "#%d START single stream -> %s", id, final_path);
        run_single_stream(id, final_url[0] ? final_url : url, referer, insecure,
                          total_size, part_path, final_path, name);
        return;
    }

    int64_t total_chunks = (total_size + WIN_CHUNK_SIZE - 1) / WIN_CHUNK_SIZE;
    if ((int64_t)target > total_chunks) target = (int)total_chunks;
    if (target < 1) target = 1;

    int64_t resume_bytes = 0;
    bool resumed = (win_state_load(id, total_size, &resume_bytes) == 0 && resume_bytes > 0);
    if (resumed) {
        struct stat st;
        if (stat(part_path, &st) != 0 || st.st_size < resume_bytes) {
            resumed = false;
            resume_bytes = 0;
        }
    }

    WinCtx *ctx = (WinCtx *)calloc(1, sizeof(WinCtx));
    if (!ctx) { fail_item(id, "Sem memoria."); return; }
    ctx->dl_id = id;
    ctx->insecure = insecure;
    ctx->ranges = true;
    ctx->total_size = total_size;
    ctx->total_chunks = total_chunks;
    ctx->win_slots = target;
    ctx->written_bytes = resume_bytes;
    ctx->recv_bytes = resume_bytes;
    ctx->next_write_chunk = resume_bytes / WIN_CHUNK_SIZE;
    ctx->next_assign_chunk = ctx->next_write_chunk;
    strncpy(ctx->url, final_url[0] ? final_url : url, sizeof(ctx->url) - 1);
    strncpy(ctx->referer, referer, sizeof(ctx->referer) - 1);
    pthread_mutex_init(&ctx->mtx, NULL);

    for (int i = 0; i < target; i++) {
        ctx->slots[i].buf = (unsigned char *)malloc(WIN_CHUNK_SIZE);
        if (!ctx->slots[i].buf) {
            for (int j = 0; j < i; j++) free(ctx->slots[j].buf);
            pthread_mutex_destroy(&ctx->mtx);
            free(ctx);
            fail_item(id, "Sem memoria para janela de download.");
            return;
        }
    }

    ctx->fd = open(part_path, O_RDWR | O_CREAT | (resumed ? 0 : O_TRUNC), 0666);
    if (ctx->fd < 0) {
        for (int i = 0; i < target; i++) free(ctx->slots[i].buf);
        pthread_mutex_destroy(&ctx->mtx);
        free(ctx);
        char em[160];
        snprintf(em, sizeof(em), "Erro ao criar arquivo em %s (errno %d).", dir, errno);
        fail_item(id, em);
        return;
    }
    if (resumed) {
        ftruncate(ctx->fd, (off_t)resume_bytes);
        lseek(ctx->fd, (off_t)resume_bytes, SEEK_SET);
    }

    pthread_mutex_lock(&g_mutex);
    idx = find_idx(id);
    if (idx >= 0) {
        DownloadItem *d = &g_items[idx];
        strncpy(d->resolved_url, ctx->url, sizeof(d->resolved_url) - 1);
        strncpy(d->name, name, sizeof(d->name) - 1);
        strncpy(d->etag, etag, sizeof(d->etag) - 1);
        d->total_size = total_size;
        d->accept_ranges = true;
        d->downloaded = resume_bytes;
        d->active_conns = target;
        d->state = DL_STATE_DOWNLOADING;
        queue_save_locked();
    }
    pthread_mutex_unlock(&g_mutex);
    ps5_notify("FlowDL: baixando", name);
    log_msg("dl", "#%d START sliding-window %d conn(s) (%lld chunks x 2 MB) -> %s (size=%lld, resumed=%lld)",
            id, target, (long long)total_chunks, final_path, (long long)total_size, (long long)resume_bytes);

    pthread_t ths[MAX_CONNS];
    int spawned = 0;
    ctx->running = target;
    for (int i = 0; i < target; i++) {
        WArg *wa = (WArg *)malloc(sizeof(WArg));
        if (!wa) {
            pthread_mutex_lock(&ctx->mtx);
            ctx->running--;
            pthread_mutex_unlock(&ctx->mtx);
            continue;
        }
        wa->ctx = ctx;
        wa->wi = i;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, WORKER_STACK_SZ);
        if (pthread_create(&ths[spawned], &attr, win_worker, wa) == 0) spawned++;
        else {
            free(wa);
            pthread_mutex_lock(&ctx->mtx);
            ctx->running--;
            pthread_mutex_unlock(&ctx->mtx);
        }
        pthread_attr_destroy(&attr);
        if (i + 1 < target && !check_item_stop(id) && g_running) {
            usleep(15 * 1000); /* gentle ramp-up: prevents 64 TLS handshakes on same microsecond */
        }
    }

    uint64_t t_spd = now_mono_ms(), t_save = t_spd, t_log = t_spd;
    int64_t prev_recv = resume_bytes;
    for (;;) {
        int did = win_flush_ready(ctx);
        if (did == 0) usleep(80 * 1000);

        int64_t recv_b = 0, disk_b = 0;
        int alive = 0;
        pthread_mutex_lock(&ctx->mtx);
        recv_b = ctx->recv_bytes;
        disk_b = ctx->written_bytes;
        alive = ctx->running;
        pthread_mutex_unlock(&ctx->mtx);

        uint64_t now = now_mono_ms();
        if (now - t_spd >= 500) {
            double dt = (double)(now - t_spd) / 1000.0;
            double spd = (dt > 0 && recv_b >= prev_recv) ? (double)(recv_b - prev_recv) / dt : 0.0;
            pthread_mutex_lock(&g_mutex);
            idx = find_idx(id);
            if (idx >= 0) {
                g_items[idx].downloaded = recv_b;
                g_items[idx].speed_bps = spd;
                g_items[idx].active_conns = alive;
                g_items[idx].updated_at = now_epoch_sec();
            }
            pthread_mutex_unlock(&g_mutex);
            prev_recv = recv_b;
            t_spd = now;
        }
        if (now - t_save >= 4000) {
            win_state_save(id, total_size, disk_b);
            pthread_mutex_lock(&g_mutex);
            queue_save_locked();
            pthread_mutex_unlock(&g_mutex);
            t_save = now;
        }
        if (now - t_log >= 10000) {
            double pct = total_size > 0 ? (double)recv_b * 100.0 / (double)total_size : 0.0;
            log_msg("dl", "#%d progress: recv=%lld MB disk=%lld MB (%.1f%%) alive=%d",
                    id, (long long)(recv_b / (1024 * 1024)), (long long)(disk_b / (1024 * 1024)), pct, alive);
            t_log = now;
        }
        if (alive <= 0) break;
    }

    for (int i = 0; i < spawned; i++) pthread_join(ths[i], NULL);
    win_flush_ready(ctx);
    fsync(ctx->fd);
    close(ctx->fd);

    int64_t final_disk = ctx->written_bytes;
    win_state_save(id, total_size, final_disk);

    pthread_mutex_lock(&g_mutex);
    idx = find_idx(id);
    if (idx >= 0) {
        DownloadItem *d = &g_items[idx];
        init_item_reqs(d);
        d->active_conns = 0;
        d->speed_bps = 0;
        d->downloaded = final_disk;
        d->updated_at = now_epoch_sec();
        if (d->cancel_req) {
            win_state_rm(id);
            if (d->delete_file_req) unlink(part_path);
            for (int i = idx; i < g_item_count - 1; i++) g_items[i] = g_items[i + 1];
            g_item_count--;
            queue_save_locked();
            log_msg("dl", "#%d CANCELLED cleanly", id);
        } else if (d->pause_req || !g_running) {
            d->state = DL_STATE_PAUSED;
            d->pause_req = 0;
            queue_save_locked();
            log_msg("dl", "#%d PAUSED at %lld / %lld bytes", id, (long long)final_disk, (long long)total_size);
        } else if (ctx->any_err) {
            d->state = DL_STATE_ERROR;
            strncpy(d->error, ctx->err, sizeof(d->error) - 1);
            queue_save_locked();
            log_msg("dl", "#%d ERROR: %s", id, ctx->err);
        } else if (final_disk >= total_size) {
            if (rename(part_path, final_path) == 0) {
                win_state_rm(id);
                d->state = DL_STATE_DONE;
                queue_save_locked();
                ps5_notify("FlowDL: concluido", d->name);
                log_msg("dl", "#%d DONE -> %s (%lld bytes)", id, final_path, (long long)final_disk);
            } else {
                d->state = DL_STATE_ERROR;
                snprintf(d->error, sizeof(d->error), "Falha ao renomear arquivo final (errno %d).", errno);
                queue_save_locked();
            }
        } else {
            d->state = DL_STATE_ERROR;
            snprintf(d->error, sizeof(d->error), "Download incompleto (%lld / %lld bytes).",
                     (long long)final_disk, (long long)total_size);
            queue_save_locked();
        }
    }
    pthread_mutex_unlock(&g_mutex);

    for (int i = 0; i < target; i++) free(ctx->slots[i].buf);
    pthread_mutex_destroy(&ctx->mtx);
    free(ctx);
}

void *engine_worker_thread(void *arg) {
    (void)arg;
    log_msg("worker", "download worker started (libSceHttp sliding-window, max %d conns)", MAX_CONNS);
    while (g_running) {
        int next_id = -1;
        pthread_mutex_lock(&g_mutex);
        for (int i = 0; i < g_item_count; i++) {
            if (g_items[i].state == DL_STATE_QUEUED) {
                next_id = g_items[i].id;
                break;
            }
        }
        pthread_mutex_unlock(&g_mutex);

        if (next_id >= 0) {
            g_active_dl_id = next_id;
            run_download(next_id);
            g_active_dl_id = -1;
        } else {
            usleep(250 * 1000);
        }
    }
    log_msg("worker", "download worker stopped");
    return NULL;
}
