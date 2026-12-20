#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>

/* Sony libSceNet / libSceSsl / libSceHttp prototypes */
int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
int sceNetPoolDestroy(int memid);

int sceSslInit(size_t poolSize);
int sceSslTerm(int libsslCtxId);

int sceHttp2Init(int libnetMemId, int libsslCtxId, size_t poolSize, int maxConns);
int sceHttp2Term(int libhttpCtxId);
int sceHttp2CreateTemplate(int libhttpCtxId, const char *userAgent, int httpVer, int autoProxyConf);
int sceHttp2DeleteTemplate(int tmplId);
int sceHttp2SetConnectTimeOut(int id, unsigned int usec);
int sceHttp2SetRecvTimeOut(int id, unsigned int usec);
int sceHttp2SetSendTimeOut(int id, unsigned int usec);
int sceHttp2SetResolveTimeOut(int id, unsigned int usec);
int sceHttp2SetAutoRedirect(int id, int isEnable);
int sceHttp2CreateRequestWithURL(int tmplId, const char *method, const char *url, uint64_t contentLength);
int sceHttp2DeleteRequest(int reqId);
int sceHttp2AddRequestHeader(int id, const char *name, const char *value, uint32_t mode);
int sceHttp2SendRequest(int reqId, const void *postData, size_t size);
int sceHttp2AbortRequest(int reqId);
int sceHttp2GetStatusCode(int reqId, int *statusCode);
int sceHttp2GetResponseContentLength(int reqId, int *result, uint64_t *contentLength);
int sceHttp2GetAllResponseHeaders(int reqId, char **header, size_t *headerSize);
int sceHttp2ReadData(int reqId, void *data, size_t size);

typedef int (*SceHttpsCallback)(int libsslCtxId, unsigned int verifyErr, void *const sslCert[], int certNum, void *userArg);
int sceHttp2SetSslCallback(int id, SceHttpsCallback cb, void *userArg);
int sceHttp2SslDisableOption(int id, unsigned int sslFlags);

#define SCE_HTTP2_HEADER_OVERWRITE      0
#define SCE_HTTP2_CONTENTLEN_EXIST      0
#define SCE_HTTP2_SSL_SERVER_VERIFY     0x01
#define SCE_HTTP2_SSL_CN_CHECK          0x04
#define SCE_HTTP2_SSL_NOT_AFTER_CHECK   0x08
#define SCE_HTTP2_SSL_NOT_BEFORE_CHECK  0x10

#define FLOWDL_USER_AGENT "Mozilla/5.0 (PlayStation; PlayStation 5/13.60) FlowDL/1.1.1"

    /* Serialize request creation/deletion in libSceHttp2 to avoid kernel race panics */
    static pthread_mutex_t g_http2_alloc_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_net_mem_id  = -1;
static int g_ssl_ctx_id  = -1;
static int g_http_ctx_id = -1;

static int ssl_verify_allow_all(int libsslCtxId, unsigned int verifyErr,
                                void *const sslCert[], int certNum, void *userArg) {
    (void)libsslCtxId;
    (void)verifyErr;
    (void)sslCert;
    (void)certNum;
    (void)userArg;
    return 0;
}

int engine_init(void) {
    if (sceNetInit() < 0) {
        log_msg("engine", "sceNetInit failed (may already be initialized)");
    }
    /* Reasonable pool sizes matching ps5dm (avoids exhausting payload process memory) */
    g_net_mem_id = sceNetPoolCreate("flowdl_net", 1 * 1024 * 1024, 0);
    if (g_net_mem_id < 0) {
        log_msg("engine", "sceNetPoolCreate failed: 0x%x", g_net_mem_id);
        return -1;
    }
    g_ssl_ctx_id = sceSslInit(12 * 1024 * 1024);
    if (g_ssl_ctx_id < 0) {
        log_msg("engine", "sceSslInit(12 MB) failed: 0x%x, trying 4 MB", g_ssl_ctx_id);
        g_ssl_ctx_id = sceSslInit(4 * 1024 * 1024);
    }
    if (g_ssl_ctx_id < 0) {
        log_msg("engine", "sceSslInit failed: 0x%x", g_ssl_ctx_id);
        return -1;
    }
    g_http_ctx_id = sceHttp2Init(g_net_mem_id, g_ssl_ctx_id, 8 * 1024 * 1024, 1);
    if (g_http_ctx_id < 0) {
        log_msg("engine", "sceHttp2Init failed: 0x%x", g_http_ctx_id);
        return -1;
    }
    log_msg("engine", "HTTP2/SSL engine ready (64-conn pool, net=%d ssl=%d http2=%d)",
            g_net_mem_id, g_ssl_ctx_id, g_http_ctx_id);
    return 0;
}

void engine_term(void) {
    if (g_http_ctx_id >= 0) {
        sceHttp2Term(g_http_ctx_id);
        g_http_ctx_id = -1;
    }
    if (g_ssl_ctx_id >= 0) {
        sceSslTerm(g_ssl_ctx_id);
        g_ssl_ctx_id = -1;
    }
    if (g_net_mem_id >= 0) {
        sceNetPoolDestroy(g_net_mem_id);
        g_net_mem_id = -1;
    }
}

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
    if (n > 0) {
        write_file_atomic(FLOWDL_SETTINGS_FILE, buf, (size_t)n);
    }
}

void settings_load(void) {
    strcpy(g_settings.default_dir, "/data/downloads");
    g_settings.default_conns_internal = 8;
    g_settings.default_conns_usb = 4;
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
    int ci = json_get_int(raw, "default_conns_internal", 8);
    int cu = json_get_int(raw, "default_conns_usb", 4);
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

void queue_save_locked(void) {
    size_t cap = 65536;
    char *buf = (char *)malloc(cap);
    if (!buf) return;
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos, "{\"next_id\":%d,\"downloads\":[", g_next_id);
    for (int i = 0; i < g_item_count; i++) {
        DownloadItem *it = &g_items[i];
        char u[MAX_URL_LEN * 2], ru[MAX_URL_LEN * 2], d[MAX_PATH_LEN * 2];
        char nm[MAX_NAME_LEN * 2], ref[MAX_REFERER_LEN * 2], err[MAX_ERR_LEN * 2];
        char ct[256], et[256];
        json_escape(u, sizeof(u), it->url);
        json_escape(ru, sizeof(ru), it->resolved_url);
        json_escape(d, sizeof(d), it->dir);
        json_escape(nm, sizeof(nm), it->name);
        json_escape(ref, sizeof(ref), it->referer);
        json_escape(err, sizeof(err), it->error);
        json_escape(ct, sizeof(ct), it->content_type);
        json_escape(et, sizeof(et), it->etag);

        const char *st = state_to_str(it->state);
        if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) {
            st = "paused";
        }
        int need = snprintf(NULL, 0,
            "%s{\"id\":%d,\"url\":\"%s\",\"resolved_url\":\"%s\",\"dir\":\"%s\",\"name\":\"%s\","
            "\"referer\":\"%s\",\"error\":\"%s\",\"content_type\":\"%s\",\"etag\":\"%s\","
            "\"conns\":%d,\"insecure\":%s,\"is_usb\":%s,\"accept_ranges\":%s,"
            "\"state\":\"%s\",\"total_size\":%lld,\"downloaded\":%lld,"
            "\"created_at\":%lld,\"updated_at\":%lld}",
            i > 0 ? "," : "", it->id, u, ru, d, nm, ref, err, ct, et,
            it->requested_conns,
            it->insecure ? "true" : "false",
            it->is_usb ? "true" : "false",
            it->accept_ranges ? "true" : "false",
            st, (long long)it->total_size, (long long)it->downloaded,
            (long long)it->created_at, (long long)it->updated_at);
        if (pos + (size_t)need + 128 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "%s{\"id\":%d,\"url\":\"%s\",\"resolved_url\":\"%s\",\"dir\":\"%s\",\"name\":\"%s\","
            "\"referer\":\"%s\",\"error\":\"%s\",\"content_type\":\"%s\",\"etag\":\"%s\","
            "\"conns\":%d,\"insecure\":%s,\"is_usb\":%s,\"accept_ranges\":%s,"
            "\"state\":\"%s\",\"total_size\":%lld,\"downloaded\":%lld,"
            "\"created_at\":%lld,\"updated_at\":%lld}",
            i > 0 ? "," : "", it->id, u, ru, d, nm, ref, err, ct, et,
            it->requested_conns,
            it->insecure ? "true" : "false",
            it->is_usb ? "true" : "false",
            it->accept_ranges ? "true" : "false",
            st, (long long)it->total_size, (long long)it->downloaded,
            (long long)it->created_at, (long long)it->updated_at);
    }
    pos += (size_t)snprintf(buf + pos, cap - pos, "]}");
    write_file_atomic(FLOWDL_QUEUE_FILE, buf, pos);
    free(buf);
}

static void init_item_reqs(DownloadItem *it) {
    it->active_req_id = -1;
    for (int i = 0; i < MAX_CONNS; i++) {
        it->worker_reqs[i] = -1;
    }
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
            json_get_string(chunk, "content_type", it->content_type, sizeof(it->content_type));
            json_get_string(chunk, "etag", it->etag, sizeof(it->etag));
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

static int find_item_idx_locked(int id) {
    for (int i = 0; i < g_item_count; i++) {
        if (g_items[i].id == id) return i;
    }
    return -1;
}

static void item_build_filepath(const DownloadItem *it, char *out, size_t out_sz) {
    size_t dlen = strlen(it->dir);
    if (dlen > 0 && it->dir[dlen - 1] == '/') {
        snprintf(out, out_sz, "%s%s", it->dir, it->name);
    } else {
        snprintf(out, out_sz, "%s/%s", it->dir, it->name);
    }
}

static void abort_all_reqs_locked(DownloadItem *it, int *out_reqs, int *out_count) {
    int n = 0;
    if (it->active_req_id >= 0 && n < MAX_CONNS + 1) {
        out_reqs[n++] = it->active_req_id;
    }
    for (int i = 0; i < MAX_CONNS; i++) {
        if (it->worker_reqs[i] >= 0) {
            out_reqs[n++] = it->worker_reqs[i];
        }
    }
    *out_count = n;
}

static void abort_req_list(const int *reqs, int count) {
    for (int i = 0; i < count; i++) {
        sceHttp2AbortRequest(reqs[i]);
    }
}

int engine_add_download(const char *url, const char *dir, const char *name,
                        const char *referer, int conns, bool insecure) {
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        return -1;
    }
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
    if (dir && dir[0]) {
        strncpy(it->dir, dir, sizeof(it->dir) - 1);
    } else {
        strncpy(it->dir, g_settings.default_dir, sizeof(it->dir) - 1);
    }
    it->is_usb = is_usb_path(it->dir);
    if (name && name[0]) {
        strncpy(it->name, name, sizeof(it->name) - 1);
        sanitize_filename(it->name);
    } else {
        extract_filename_from_url(url, it->name, sizeof(it->name));
        if (!it->name[0]) {
            snprintf(it->name, sizeof(it->name), "flowdl_%d.bin", it->id);
        }
    }
    if (referer && referer[0]) {
        strncpy(it->referer, referer, sizeof(it->referer) - 1);
    }
    it->requested_conns = (conns < 0) ? 0 : (conns > MAX_CONNS ? MAX_CONNS : conns);
    it->insecure = insecure;
    it->state = DL_STATE_QUEUED;
    it->total_size = -1;
    it->downloaded = 0;
    it->created_at = now_epoch_sec();
    it->updated_at = it->created_at;

    int id = it->id;
    queue_save_locked();
    pthread_mutex_unlock(&g_mutex);

    log_msg("queue", "added #%d -> %s/%s (usb=%d, req_conns=%d)",
            id, it->dir, it->name, it->is_usb ? 1 : 0, it->requested_conns);
    return id;
}

int engine_pause_download(int id) {
    int reqs[MAX_CONNS + 1];
    int rcnt = 0;

    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx < 0) {
        pthread_mutex_unlock(&g_mutex);
        return -1;
    }
    DownloadItem *it = &g_items[idx];
    if (it->state == DL_STATE_QUEUED) {
        it->state = DL_STATE_PAUSED;
        it->speed_bps = 0;
        it->active_conns = 0;
        it->updated_at = now_epoch_sec();
        queue_save_locked();
        pthread_mutex_unlock(&g_mutex);
        log_msg("dl", "#%d paused from queue", id);
        return 0;
    }
    if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) {
        it->pause_req = 1;
        abort_all_reqs_locked(it, reqs, &rcnt);
        pthread_mutex_unlock(&g_mutex);
        abort_req_list(reqs, rcnt);
        log_msg("dl", "#%d instant pause requested (%d active req(s) aborted)", id, rcnt);
        return 0;
    }
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

int engine_resume_download(int id) {
    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx < 0) {
        pthread_mutex_unlock(&g_mutex);
        return -1;
    }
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

int engine_retry_download(int id) {
    return engine_resume_download(id);
}

int engine_replace_url(int id, const char *new_url) {
    if (!new_url || (strncmp(new_url, "http://", 7) != 0 && strncmp(new_url, "https://", 8) != 0)) {
        return -1;
    }
    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx < 0) {
        pthread_mutex_unlock(&g_mutex);
        return -1;
    }
    DownloadItem *it = &g_items[idx];
    strncpy(it->url, new_url, sizeof(it->url) - 1);
    it->url[sizeof(it->url) - 1] = '\0';
    it->resolved_url[0] = '\0';
    it->error[0] = '\0';
    it->downloaded = 0;
    it->total_size = -1;
    it->pause_req = 0;
    it->cancel_req = 0;
    it->state = DL_STATE_QUEUED;
    it->updated_at = now_epoch_sec();
    extract_filename_from_url(new_url, it->name, sizeof(it->name));
    if (!it->name[0]) snprintf(it->name, sizeof(it->name), "flowdl_%d.bin", it->id);
    queue_save_locked();
    pthread_mutex_unlock(&g_mutex);
    log_msg("dl", "#%d URL replaced -> %s", id, new_url);
    return 0;
}

int engine_delete_download(int id, bool delete_file) {
    int reqs[MAX_CONNS + 1];
    int rcnt = 0;

    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx < 0) {
        pthread_mutex_unlock(&g_mutex);
        return -1;
    }
    DownloadItem *it = &g_items[idx];
    if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) {
        it->cancel_req = 1;
        it->delete_file_req = delete_file ? 1 : 0;
        abort_all_reqs_locked(it, reqs, &rcnt);
        pthread_mutex_unlock(&g_mutex);
        abort_req_list(reqs, rcnt);
        log_msg("dl", "#%d instant cancel requested (%d req(s) aborted, rm=%d)",
                id, rcnt, delete_file ? 1 : 0);
        return 0;
    }
    char path[MAX_PATH_LEN + MAX_NAME_LEN + 8];
    char part[MAX_PATH_LEN + MAX_NAME_LEN + 16];
    char spath[MAX_PATH_LEN];
    item_build_filepath(it, path, sizeof(path));
    snprintf(part, sizeof(part), "%s.flowpart", path);
    seg_state_path(id, spath, sizeof(spath));
    unlink(spath);
    if (delete_file) {
        unlink(part);
        if (it->state != DL_STATE_DONE) {
            unlink(path);
        }
    }
    for (int i = idx; i < g_item_count - 1; i++) {
        g_items[i] = g_items[i + 1];
    }
    g_item_count--;
    queue_save_locked();
    pthread_mutex_unlock(&g_mutex);
    log_msg("dl", "#%d removed from queue", id);
    return 0;
}

static bool get_header_value(const char *headers, size_t headers_len,
                             const char *name, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!headers || headers_len == 0) return false;
    size_t nlen = strlen(name);
    const char *p = headers;
    const char *end = headers + headers_len;

    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        size_t llen = (size_t)(eol - p);
        while (llen > 0 && p[llen - 1] == '\r') llen--;
        if (llen > nlen + 1 && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *val = p + nlen + 1;
            const char *vend = p + llen;
            while (val < vend && (*val == ' ' || *val == '\t')) val++;
            size_t vlen = (size_t)(vend - val);
            if (vlen >= out_sz) vlen = out_sz - 1;
            memcpy(out, val, vlen);
            out[vlen] = '\0';
            return true;
        }
        p = (eol < end) ? eol + 1 : end;
    }
    return false;
}

static void resolve_relative_url(const char *base, const char *loc, char *out, size_t out_sz) {
    if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) {
        strncpy(out, loc, out_sz - 1);
        out[out_sz - 1] = '\0';
        return;
    }
    const char *scheme_end = strstr(base, "://");
    if (!scheme_end) {
        strncpy(out, loc, out_sz - 1);
        out[out_sz - 1] = '\0';
        return;
    }
    const char *host_start = scheme_end + 3;
    const char *path_start = strchr(host_start, '/');
    size_t origin_len = path_start ? (size_t)(path_start - base) : strlen(base);
    if (loc[0] == '/') {
        snprintf(out, out_sz, "%.*s%s", (int)origin_len, base, loc);
    } else {
        const char *last_slash = strrchr(host_start, '/');
        if (last_slash) {
            size_t prefix = (size_t)(last_slash - base + 1);
            snprintf(out, out_sz, "%.*s%s", (int)prefix, base, loc);
        } else {
            snprintf(out, out_sz, "%.*s/%s", (int)origin_len, base, loc);
        }
    }
}

#define FLOWDL_RCVBUF_WANT (512 * 1024)
static int g_rcvbuf_logged = 0;

/* Same proven optimization as PS5-Download-Manager: raise SO_RCVBUF from 64 KB to 512 KB */
static void raise_rcvbuf(void) {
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
        if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &cur, &len) != 0 || cur >= FLOWDL_RCVBUF_WANT) continue;
        int want = FLOWDL_RCVBUF_WANT;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want));
        int now = 0;
        len = sizeof(now);
        getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &now, &len);
        if (now > cur) raised++;
        before = cur;
        after = now;
    }
    if (g_rcvbuf_logged < 3) {
        g_rcvbuf_logged++;
        log_msg("http2", "rcvbuf: %d socket(s), %d raised (%d KB -> %d KB)",
                found, raised, before / 1024, after / 1024);
    }
}

static int create_http_template(bool insecure) {
    log_msg("http2", "creating template (ctx=%d, insecure=%d)", g_http_ctx_id, insecure ? 1 : 0);
    int tmpl = sceHttp2CreateTemplate(g_http_ctx_id, FLOWDL_USER_AGENT, 3, 1);
    log_msg("http2", "template=%d (0x%08x)", tmpl, (unsigned)tmpl);
    if (tmpl < 0) return tmpl;
    sceHttp2SetConnectTimeOut(tmpl, 15 * 1000000U);
    sceHttp2SetSendTimeOut(tmpl, 15 * 1000000U);
    sceHttp2SetRecvTimeOut(tmpl, 25 * 1000000U);
    /* CRITICAL (proven in PS5-Download-Manager on FW 13.60):
     * NEVER call sceHttp2SslDisableOption / sceHttpsDisableOption (hangs and kills process).
     * Skipping cert verification MUST use ONLY the SSL callback returning 0.
     * PS5 has no system CA list (-1), so also apply callback when default_insecure is on. */
    if (insecure || g_settings.default_insecure) {
        sceHttp2SetSslCallback(tmpl, ssl_verify_allow_all, NULL);
    }
    return tmpl;
}

static void set_item_error(int id, const char *msg) {
    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx >= 0) {
        DownloadItem *it = &g_items[idx];
        it->state = DL_STATE_ERROR;
        it->speed_bps = 0;
        it->active_conns = 0;
        init_item_reqs(it);
        strncpy(it->error, msg, sizeof(it->error) - 1);
        it->updated_at = now_epoch_sec();
        queue_save_locked();
        ps5_notify("FlowDL: erro no download", it->name);
    }
    pthread_mutex_unlock(&g_mutex);
    log_msg("dl", "#%d ERROR: %s", id, msg);
}

/* Segmented state file for exact multi-connection resume */
typedef struct {
    int64_t total_size;
    int32_t num_segs;
    int32_t reserved;
    int64_t start[MAX_CONNS];
    int64_t end[MAX_CONNS];     /* inclusive */
    int64_t done[MAX_CONNS];    /* bytes written in this segment */
} SegState;

static int seg_state_load(int id, SegState *ss, int64_t expected_total) {
    char path[MAX_PATH_LEN];
    seg_state_path(id, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, ss, sizeof(*ss));
    close(fd);
    if (n != (ssize_t)sizeof(*ss)) return -1;
    if (ss->total_size != expected_total || ss->num_segs < 1 || ss->num_segs > MAX_CONNS) return -1;
    return 0;
}

static void seg_state_save(int id, const SegState *ss) {
    char path[MAX_PATH_LEN];
    seg_state_path(id, path, sizeof(path));
    write_file_atomic(path, (const char *)ss, sizeof(*ss));
}

static void seg_state_remove(int id) {
    char path[MAX_PATH_LEN];
    seg_state_path(id, path, sizeof(path));
    unlink(path);
}

/* Shared context for a multi-connection download */
typedef struct {
    int             dl_id;
    int             tmpl;
    int             fd;
    char            url[MAX_URL_LEN];
    char            referer[MAX_REFERER_LEN];
    SegState        seg;
    pthread_mutex_t write_mtx;
    volatile int    any_error;
    char            first_err[MAX_ERR_LEN];
    volatile int    running_workers;
} MultiCtx;

typedef struct {
    MultiCtx *ctx;
    int       widx;
} WorkerArg;

static void *segment_worker(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    MultiCtx *ctx = wa->ctx;
    int wi = wa->widx;
    free(wa);

    int64_t cur = ctx->seg.start[wi] + ctx->seg.done[wi];
    int64_t end = ctx->seg.end[wi];
    if (cur > end) {
        goto done_worker;
    }

    unsigned char *flush_buf = (unsigned char *)malloc(SEG_FLUSH_SIZE);
    unsigned char *recv_buf = (unsigned char *)malloc(RECV_CHUNK_SIZE);
    if (!flush_buf || !recv_buf) {
        free(flush_buf);
        free(recv_buf);
        pthread_mutex_lock(&ctx->write_mtx);
        if (!ctx->any_error) {
            ctx->any_error = 1;
            strcpy(ctx->first_err, "Memoria insuficiente para worker de download.");
        }
        pthread_mutex_unlock(&ctx->write_mtx);
        goto done_worker;
    }

    int retries = 0;
    while (cur <= end && g_running && !ctx->any_error) {
        pthread_mutex_lock(&g_mutex);
        int idx = find_item_idx_locked(ctx->dl_id);
        int stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
        pthread_mutex_unlock(&g_mutex);
        if (stop) break;

        pthread_mutex_lock(&g_http2_alloc_mtx);
        int req = sceHttp2CreateRequestWithURL(ctx->tmpl, "GET", ctx->url, 0);
        pthread_mutex_unlock(&g_http2_alloc_mtx);
        if (req < 0) {
            if (++retries > 3) break;
            usleep(400 * 1000);
            continue;
        }
        if (ctx->referer[0]) {
            sceHttp2AddRequestHeader(req, "Referer", ctx->referer, SCE_HTTP2_HEADER_OVERWRITE);
        }
        sceHttp2AddRequestHeader(req, "Accept", "*/*", SCE_HTTP2_HEADER_OVERWRITE);
        char rhdr[96];
        snprintf(rhdr, sizeof(rhdr), "bytes=%lld-%lld", (long long)cur, (long long)end);
        sceHttp2AddRequestHeader(req, "Range", rhdr, SCE_HTTP2_HEADER_OVERWRITE);

        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(ctx->dl_id);
        if (idx >= 0) g_items[idx].worker_reqs[wi] = req;
        pthread_mutex_unlock(&g_mutex);

        int sr = sceHttp2SendRequest(req, NULL, 0);
        int status = 0;
        if (sr < 0 || sceHttp2GetStatusCode(req, &status) < 0 || (status != 206 && status != 200)) {
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(ctx->dl_id);
            if (idx >= 0) g_items[idx].worker_reqs[wi] = -1;
            int user_stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
            pthread_mutex_unlock(&g_mutex);
            sceHttp2DeleteRequest(req);
            if (user_stop || !g_running) break;
            if (++retries > 4) {
                pthread_mutex_lock(&ctx->write_mtx);
                if (!ctx->any_error) {
                    ctx->any_error = 1;
                    snprintf(ctx->first_err, sizeof(ctx->first_err),
                             "Worker %d falhou (HTTP %d, sr=0x%08x).", wi, status, (unsigned)sr);
                }
                pthread_mutex_unlock(&ctx->write_mtx);
                break;
            }
            usleep(600 * 1000);
            continue;
        }

        retries = 0;
        size_t buf_used = 0;
        int64_t buf_off = cur;
        bool seg_err = false;

        while (cur <= end && g_running && !ctx->any_error) {
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(ctx->dl_id);
            stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
            pthread_mutex_unlock(&g_mutex);
            if (stop) break;

            int64_t want = end - cur + 1;
            if (want > RECV_CHUNK_SIZE) want = RECV_CHUNK_SIZE;
            int n = sceHttp2ReadData(req, recv_buf, (size_t)want);
            if (n <= 0) {
                if (n < 0) seg_err = true;
                break;
            }
            if (buf_used + (size_t)n > SEG_FLUSH_SIZE) {
                /* Single mutex-serialized 1 MB burst write (friendly to USB/exFAT & SSD) */
                pthread_mutex_lock(&ctx->write_mtx);
                size_t w = 0;
                while (w < buf_used) {
                    lseek(ctx->fd, (off_t)(buf_off + (int64_t)w), SEEK_SET);
                    ssize_t wn = write(ctx->fd, flush_buf + w, buf_used - w);
                    if (wn <= 0) {
                        ctx->any_error = 1;
                        snprintf(ctx->first_err, sizeof(ctx->first_err),
                                 "Erro de escrita em disco (errno %d).", errno);
                        break;
                    }
                    w += (size_t)wn;
                }
                if (!ctx->any_error) {
                    ctx->seg.done[wi] += (int64_t)buf_used;
                }
                pthread_mutex_unlock(&ctx->write_mtx);
                if (ctx->any_error) break;
                buf_off += (int64_t)buf_used;
                buf_used = 0;
            }
            memcpy(flush_buf + buf_used, recv_buf, (size_t)n);
            buf_used += (size_t)n;
            cur += (int64_t)n;
        }

        /* Flush remaining bytes */
        if (buf_used > 0 && !ctx->any_error) {
            pthread_mutex_lock(&ctx->write_mtx);
            size_t w = 0;
            while (w < buf_used) {
                lseek(ctx->fd, (off_t)(buf_off + (int64_t)w), SEEK_SET);
                ssize_t wn = write(ctx->fd, flush_buf + w, buf_used - w);
                if (wn <= 0) {
                    ctx->any_error = 1;
                    snprintf(ctx->first_err, sizeof(ctx->first_err),
                             "Erro de escrita em disco (errno %d).", errno);
                    break;
                }
                w += (size_t)wn;
            }
            if (!ctx->any_error) {
                ctx->seg.done[wi] += (int64_t)buf_used;
            }
            pthread_mutex_unlock(&ctx->write_mtx);
        }

        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(ctx->dl_id);
        if (idx >= 0) g_items[idx].worker_reqs[wi] = -1;
        pthread_mutex_unlock(&g_mutex);

        sceHttp2DeleteRequest(req);

        if (seg_err && !ctx->any_error && cur <= end) {
            if (++retries > 4) {
                pthread_mutex_lock(&ctx->write_mtx);
                if (!ctx->any_error) {
                    ctx->any_error = 1;
                    snprintf(ctx->first_err, sizeof(ctx->first_err),
                             "Worker %d perdeu a conexao apos varias tentativas.", wi);
                }
                pthread_mutex_unlock(&ctx->write_mtx);
                break;
            }
            usleep(500 * 1000);
        }
    }

    free(flush_buf);
    free(recv_buf);

done_worker:
    pthread_mutex_lock(&ctx->write_mtx);
    ctx->running_workers--;
    pthread_mutex_unlock(&ctx->write_mtx);
    return NULL;
}

static void strip_url_fragment(char *url) {
    char *hash = strchr(url, '#');
    if (hash) *hash = '\0';
}

int engine_http_get_text(const char *url, const char *auth_bearer,
                         char *out_buf, size_t out_sz, int *out_status) {
    if (out_status) *out_status = 0;
    if (out_buf && out_sz > 0) out_buf[0] = '\0';
    int tmpl = create_http_template(true);
    if (tmpl < 0) return -1;
    int req = sceHttp2CreateRequestWithURL(tmpl, "GET", url, 0);
    if (req < 0) { sceHttp2DeleteTemplate(tmpl); return -2; }
    if (auth_bearer && auth_bearer[0]) {
        char hdr[320];
        snprintf(hdr, sizeof(hdr), "Bearer %s", auth_bearer);
        sceHttp2AddRequestHeader(req, "Authorization", hdr, SCE_HTTP2_HEADER_OVERWRITE);
    }
    sceHttp2AddRequestHeader(req, "Accept", "application/json", SCE_HTTP2_HEADER_OVERWRITE);
    int sr = sceHttp2SendRequest(req, NULL, 0);
    if (sr < 0) {
        sceHttp2DeleteRequest(req);
        sceHttp2DeleteTemplate(tmpl);
        return sr;
    }
    int st = 0;
    sceHttp2GetStatusCode(req, &st);
    if (out_status) *out_status = st;
    size_t pos = 0;
    while (pos + 1 < out_sz) {
        int n = sceHttp2ReadData(req, out_buf + pos, out_sz - 1 - pos);
        if (n <= 0) break;
        pos += (size_t)n;
    }
    out_buf[pos] = '\0';
    sceHttp2DeleteRequest(req);
    sceHttp2DeleteTemplate(tmpl);
    return 0;
}

int engine_http_post_form(const char *url, const char *auth_bearer,
                          const char *content_type, const char *body,
                          char *out_buf, size_t out_sz, int *out_status) {
    if (out_status) *out_status = 0;
    if (out_buf && out_sz > 0) out_buf[0] = '\0';
    int tmpl = create_http_template(true);
    if (tmpl < 0) return -1;
    size_t blen = body ? strlen(body) : 0;
    int req = sceHttp2CreateRequestWithURL(tmpl, "POST", url, blen);
    if (req < 0) { sceHttp2DeleteTemplate(tmpl); return -2; }
    if (auth_bearer && auth_bearer[0]) {
        char hdr[320];
        snprintf(hdr, sizeof(hdr), "Bearer %s", auth_bearer);
        sceHttp2AddRequestHeader(req, "Authorization", hdr, SCE_HTTP2_HEADER_OVERWRITE);
    }
    if (content_type && content_type[0]) {
        sceHttp2AddRequestHeader(req, "Content-Type", content_type, SCE_HTTP2_HEADER_OVERWRITE);
    }
    sceHttp2AddRequestHeader(req, "Accept", "application/json", SCE_HTTP2_HEADER_OVERWRITE);
    int sr = sceHttp2SendRequest(req, body, blen);
    if (sr < 0) {
        sceHttp2DeleteRequest(req);
        sceHttp2DeleteTemplate(tmpl);
        return sr;
    }
    int st = 0;
    sceHttp2GetStatusCode(req, &st);
    if (out_status) *out_status = st;
    size_t pos = 0;
    while (pos + 1 < out_sz) {
        int n = sceHttp2ReadData(req, out_buf + pos, out_sz - 1 - pos);
        if (n <= 0) break;
        pos += (size_t)n;
    }
    out_buf[pos] = '\0';
    sceHttp2DeleteRequest(req);
    sceHttp2DeleteTemplate(tmpl);
    return 0;
}

bool engine_probe_is_file(const char *url, int *out_status, int64_t *out_size) {
    if (out_status) *out_status = 0;
    if (out_size) *out_size = -1;
    char clean[MAX_URL_LEN];
    strncpy(clean, url, sizeof(clean) - 1);
    clean[sizeof(clean) - 1] = '\0';
    strip_url_fragment(clean);

    int tmpl = create_http_template(true);
    if (tmpl < 0) return false;
    int req = sceHttp2CreateRequestWithURL(tmpl, "GET", clean, 0);
    if (req < 0) { sceHttp2DeleteTemplate(tmpl); return false; }
    sceHttp2AddRequestHeader(req, "Accept", "*/*", SCE_HTTP2_HEADER_OVERWRITE);
    /* Do NOT send Range: bytes=0-0 here: Content-Length would be 1 byte instead of real file size.
     * Reading only 256 bytes and deleting the request checks both HTML and full Content-Length! */

    int sr = sceHttp2SendRequest(req, NULL, 0);
    int st = 0;
    if (sr < 0 || sceHttp2GetStatusCode(req, &st) < 0) {
        sceHttp2DeleteRequest(req);
        sceHttp2DeleteTemplate(tmpl);
        return false;
    }
    if (out_status) *out_status = st;
    if (st != 200 && st != 206) {
        sceHttp2DeleteRequest(req);
        sceHttp2DeleteTemplate(tmpl);
        return false;
    }
    int cl_res = -1;
    uint64_t cl_val = 0;
    if (sceHttp2GetResponseContentLength(req, &cl_res, &cl_val) == 0 && cl_res == SCE_HTTP2_CONTENTLEN_EXIST) {
        if (out_size) *out_size = (int64_t)cl_val;
    }
    char sniff[256];
    int sn = sceHttp2ReadData(req, sniff, sizeof(sniff) - 1);
    bool is_html = false;
    if (sn > 0) {
        sniff[sn] = '\0';
        if (strcasestr(sniff, "<!doctype html") || strcasestr(sniff, "<html")) {
            is_html = true;
        }
    }
    sceHttp2DeleteRequest(req);
    sceHttp2DeleteTemplate(tmpl);
    return !is_html;
}

static bool probe_url(int id, int tmpl, char *url, size_t url_sz, const char *referer,
                      int64_t *out_size, bool *out_ranges,
                      char *out_ct, size_t ct_sz,
                      char *out_cd, size_t cd_sz,
                      char *out_etag, size_t etag_sz,
                      char *out_err, size_t err_sz) {
    *out_size = -1;
    *out_ranges = false;
    out_ct[0] = out_cd[0] = out_etag[0] = out_err[0] = '\0';

    strip_url_fragment(url);
    for (int hop = 0; hop < MAX_REDIR_HOPS; hop++) {
        pthread_mutex_lock(&g_mutex);
        int idx = find_item_idx_locked(id);
        int stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
        pthread_mutex_unlock(&g_mutex);
        if (stop) return false;

        log_msg("probe", "#%d hop %d -> %s", id, hop + 1, url);
        int req = sceHttp2CreateRequestWithURL(tmpl, "GET", url, 0);
        if (req < 0) {
            snprintf(out_err, err_sz, "Falha ao criar requisicao (0x%08x).", (unsigned)req);
            return false;
        }
        if (referer[0]) {
            sceHttp2AddRequestHeader(req, "Referer", referer, SCE_HTTP2_HEADER_OVERWRITE);
        }
        sceHttp2AddRequestHeader(req, "Accept", "*/*", SCE_HTTP2_HEADER_OVERWRITE);
        /* Do NOT send Range: bytes=0-0 here: Content-Length would be 1 byte instead of real file size! */

        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        if (idx >= 0) g_items[idx].active_req_id = req;
        pthread_mutex_unlock(&g_mutex);

        int sr = sceHttp2SendRequest(req, NULL, 0);
        int status = 0;
        if (sr < 0 || sceHttp2GetStatusCode(req, &status) < 0) {
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            if (idx >= 0) g_items[idx].active_req_id = -1;
            int user_stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
            pthread_mutex_unlock(&g_mutex);
            sceHttp2DeleteRequest(req);
            if (!user_stop) {
                if ((unsigned)sr == 0x8095f00cU) {
                    snprintf(out_err, err_sz, "Certificado SSL nao confiado pelo PS5 (0x8095f00c). Use link direto HTTP/CDN ou Debrid.");
                } else {
                    snprintf(out_err, err_sz, "Erro de rede/SSL ao consultar link (0x%08x).", (unsigned)sr);
                }
            }
            return false;
        }

        log_msg("probe", "#%d HTTP %d", id, status);
        raise_rcvbuf();
        if (status != 200 && status != 206) {
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            if (idx >= 0) g_items[idx].active_req_id = -1;
            pthread_mutex_unlock(&g_mutex);
            sceHttp2DeleteRequest(req);
            snprintf(out_err, err_sz, "Servidor respondeu HTTP %d.", status);
            return false;
        }

        *out_ranges = (status == 206);
        int cl_res = -1;
        uint64_t cl_val = 0;
        if (sceHttp2GetResponseContentLength(req, &cl_res, &cl_val) == 0 && cl_res == SCE_HTTP2_CONTENTLEN_EXIST) {
            *out_size = (int64_t)cl_val;
        }
        /* Read up to 256 bytes to detect HTML pages without calling GetAllResponseHeaders */
        char sniff[256];
        int sn = sceHttp2ReadData(req, sniff, sizeof(sniff) - 1);
        if (sn > 0) {
            sniff[sn] = '\0';
            if (strcasestr(sniff, "<!doctype html") || strcasestr(sniff, "<html")) {
                pthread_mutex_lock(&g_mutex);
                idx = find_item_idx_locked(id);
                if (idx >= 0) g_items[idx].active_req_id = -1;
                pthread_mutex_unlock(&g_mutex);
                sceHttp2DeleteRequest(req);
                snprintf(out_err, err_sz, "Pagina HTML detectada — abrindo navegador do PS5 para capturar o link direto.");
                catch_start(id, url);
                return false;
            }
        }

        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        if (idx >= 0) g_items[idx].active_req_id = -1;
        pthread_mutex_unlock(&g_mutex);
        sceHttp2DeleteRequest(req);
        return true;
    }

    snprintf(out_err, err_sz, "Muitos redirecionamentos HTTP.");
    return false;
}

static void run_download_single(int id, int tmpl, const char *url, const char *dir,
                                const char *name, const char *referer,
                                int64_t total_size, bool accept_ranges) {
    char final_path[MAX_PATH_LEN + MAX_NAME_LEN + 8];
    char part_path[MAX_PATH_LEN + MAX_NAME_LEN + 16];
    snprintf(final_path, sizeof(final_path), "%s/%s", dir, name);
    snprintf(part_path, sizeof(part_path), "%s.flowpart", final_path);

    int64_t resume_offset = 0;
    struct stat st;
    if (accept_ranges && stat(part_path, &st) == 0 && st.st_size > 0) {
        resume_offset = (int64_t)st.st_size;
    }

    int req = sceHttp2CreateRequestWithURL(tmpl, "GET", url, 0);
    if (req < 0) {
        set_item_error(id, "Falha ao criar requisicao.");
        return;
    }
    if (referer[0]) sceHttp2AddRequestHeader(req, "Referer", referer, SCE_HTTP2_HEADER_OVERWRITE);
    sceHttp2AddRequestHeader(req, "Accept", "*/*", SCE_HTTP2_HEADER_OVERWRITE);
    if (resume_offset > 0) {
        char rhdr[64];
        snprintf(rhdr, sizeof(rhdr), "bytes=%lld-", (long long)resume_offset);
        sceHttp2AddRequestHeader(req, "Range", rhdr, SCE_HTTP2_HEADER_OVERWRITE);
    }

    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx >= 0) {
        g_items[idx].active_req_id = req;
        g_items[idx].active_conns = 1;
        g_items[idx].state = DL_STATE_DOWNLOADING;
        queue_save_locked();
        ps5_notify("FlowDL: baixando", g_items[idx].name);
    }
    pthread_mutex_unlock(&g_mutex);

    int status = 0;
    if (sceHttp2SendRequest(req, NULL, 0) < 0 || sceHttp2GetStatusCode(req, &status) < 0 || (status != 200 && status != 206)) {
        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        int ustop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
        if (idx >= 0) g_items[idx].active_req_id = -1;
        pthread_mutex_unlock(&g_mutex);
        sceHttp2DeleteRequest(req);
        if (!ustop) {
            char em[128];
            snprintf(em, sizeof(em), "Servidor respondeu HTTP %d.", status);
            set_item_error(id, em);
        }
        return;
    }
    if (status == 200 && resume_offset > 0) resume_offset = 0;

    int fd = open(part_path, O_WRONLY | O_CREAT | (resume_offset > 0 ? 0 : O_TRUNC), 0666);
    if (fd < 0) {
        sceHttp2DeleteRequest(req);
        char em[128];
        snprintf(em, sizeof(em), "Erro ao abrir arquivo em %s (errno %d).", dir, errno);
        set_item_error(id, em);
        return;
    }
    if (resume_offset > 0) lseek(fd, (off_t)resume_offset, SEEK_SET);

    unsigned char *io_buf = (unsigned char *)malloc(IO_BUF_SIZE);
    unsigned char *recv_buf = (unsigned char *)malloc(RECV_CHUNK_SIZE);
    size_t io_used = 0;
    int64_t total_written = resume_offset;
    uint64_t t_last_speed = now_mono_ms();
    int64_t bytes_since = 0;
    bool write_failed = false;

    for (;;) {
        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        int stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
        pthread_mutex_unlock(&g_mutex);
        if (stop || !g_running) break;

        int n = sceHttp2ReadData(req, recv_buf, RECV_CHUNK_SIZE);
        if (n <= 0) break;

        if (io_used + (size_t)n > IO_BUF_SIZE) {
            size_t w = 0;
            while (w < io_used) {
                ssize_t wn = write(fd, io_buf + w, io_used - w);
                if (wn <= 0) { write_failed = true; break; }
                w += (size_t)wn;
            }
            if (write_failed) {
                set_item_error(id, "Erro de escrita em disco.");
                break;
            }
            total_written += (int64_t)io_used;
            io_used = 0;
        }
        memcpy(io_buf + io_used, recv_buf, (size_t)n);
        io_used += (size_t)n;
        bytes_since += (int64_t)n;

        uint64_t now = now_mono_ms();
        if (now - t_last_speed >= 500) {
            double spd = (double)bytes_since / ((double)(now - t_last_speed) / 1000.0);
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            if (idx >= 0) {
                g_items[idx].downloaded = total_written + (int64_t)io_used;
                g_items[idx].speed_bps = spd;
                g_items[idx].updated_at = now_epoch_sec();
            }
            pthread_mutex_unlock(&g_mutex);
            bytes_since = 0;
            t_last_speed = now;
        }
    }

    if (!write_failed && io_used > 0) {
        size_t w = 0;
        while (w < io_used) {
            ssize_t wn = write(fd, io_buf + w, io_used - w);
            if (wn <= 0) { write_failed = true; break; }
            w += (size_t)wn;
        }
        if (!write_failed) total_written += (int64_t)io_used;
    }
    fsync(fd);
    close(fd);
    free(io_buf);
    free(recv_buf);
    sceHttp2DeleteRequest(req);

    pthread_mutex_lock(&g_mutex);
    idx = find_item_idx_locked(id);
    if (idx >= 0) {
        DownloadItem *it = &g_items[idx];
        it->active_req_id = -1;
        it->active_conns = 0;
        it->speed_bps = 0;
        it->downloaded = total_written;
        it->updated_at = now_epoch_sec();
        if (it->cancel_req) {
            if (it->delete_file_req) unlink(part_path);
            for (int i = idx; i < g_item_count - 1; i++) g_items[i] = g_items[i + 1];
            g_item_count--;
            queue_save_locked();
        } else if (it->pause_req || !g_running) {
            it->state = DL_STATE_PAUSED;
            it->pause_req = 0;
            queue_save_locked();
        } else if (!write_failed && (total_size < 0 || total_written >= total_size)) {
            if (rename(part_path, final_path) == 0) {
                it->state = DL_STATE_DONE;
                if (it->total_size < 0) it->total_size = total_written;
                queue_save_locked();
                ps5_notify("FlowDL: concluido", it->name);
            } else {
                it->state = DL_STATE_ERROR;
                snprintf(it->error, sizeof(it->error), "Falha ao renomear arquivo final.");
                queue_save_locked();
            }
        }
    }
    pthread_mutex_unlock(&g_mutex);
}

static void run_download_item(int id) {
    char url[MAX_URL_LEN], dir[MAX_PATH_LEN], name[MAX_NAME_LEN], referer[MAX_REFERER_LEN];
    bool insecure = true;
    int req_conns = 0;

    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx < 0) {
        pthread_mutex_unlock(&g_mutex);
        return;
    }
    DownloadItem *it = &g_items[idx];
    it->state = DL_STATE_PROBING;
    it->pause_req = 0;
    it->cancel_req = 0;
    it->error[0] = '\0';
    it->is_usb = is_usb_path(it->dir);
    strncpy(url, it->resolved_url[0] ? it->resolved_url : it->url, sizeof(url) - 1);
    url[sizeof(url) - 1] = '\0';
    strncpy(dir, it->dir, sizeof(dir) - 1);
    strncpy(name, it->name, sizeof(name) - 1);
    strncpy(referer, it->referer, sizeof(referer) - 1);
    insecure = it->insecure;
    req_conns = it->requested_conns;
    int def_int = g_settings.default_conns_internal;
    int def_usb = g_settings.default_conns_usb;
    pthread_mutex_unlock(&g_mutex);

    ensure_dir_recursive(dir);

    int tmpl = create_http_template(insecure);
    if (tmpl < 0) {
        set_item_error(id, "Falha ao criar template HTTP no PS5.");
        return;
    }

    int64_t total_size = -1;
    bool accept_ranges = false;
    char ct[128], cd[512], etag[128], perr[MAX_ERR_LEN];

    if (!probe_url(id, tmpl, url, sizeof(url), referer,
                   &total_size, &accept_ranges,
                   ct, sizeof(ct), cd, sizeof(cd), etag, sizeof(etag),
                   perr, sizeof(perr))) {
        sceHttp2DeleteTemplate(tmpl);
        if (perr[0]) set_item_error(id, perr);
        else {
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            if (idx >= 0) {
                if (g_items[idx].cancel_req) {
                    for (int i = idx; i < g_item_count - 1; i++) g_items[i] = g_items[i + 1];
                    g_item_count--;
                } else {
                    g_items[idx].state = DL_STATE_PAUSED;
                    g_items[idx].pause_req = 0;
                }
                queue_save_locked();
            }
            pthread_mutex_unlock(&g_mutex);
        }
        return;
    }

    char cd_name[MAX_NAME_LEN];
    extract_filename_from_cd(cd, cd_name, sizeof(cd_name));
    if (cd_name[0] && (strncmp(name, "flowdl_", 7) == 0 || strchr(name, '.') == NULL)) {
        strncpy(name, cd_name, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
    }

    int64_t disk_free = 0;
    if (total_size > 0 && get_disk_space(dir, NULL, &disk_free) == 0 && total_size > disk_free) {
        sceHttp2DeleteTemplate(tmpl);
        char em[160];
        snprintf(em, sizeof(em), "Espaco insuficiente em %s (livre: %.1f GB).",
                 dir, (double)disk_free / (1024.0 * 1024.0 * 1024.0));
        set_item_error(id, em);
        return;
    }

    pthread_mutex_lock(&g_mutex);
    idx = find_item_idx_locked(id);
    if (idx >= 0) {
        strncpy(g_items[idx].resolved_url, url, sizeof(g_items[idx].resolved_url) - 1);
        strncpy(g_items[idx].name, name, sizeof(g_items[idx].name) - 1);
        strncpy(g_items[idx].content_type, ct, sizeof(g_items[idx].content_type) - 1);
        strncpy(g_items[idx].etag, etag, sizeof(g_items[idx].etag) - 1);
        g_items[idx].total_size = total_size;
        g_items[idx].accept_ranges = accept_ranges;
        queue_save_locked();
    }
    pthread_mutex_unlock(&g_mutex);

    int target_conns = req_conns;
    if (target_conns <= 0) {
        target_conns = is_usb_path(dir) ? def_usb : def_int;
    }
    if (target_conns > MAX_SAFE_WORKERS) {
        log_msg("dl", "#%d capping concurrent workers %d -> %d for PS5 kernel stability",
                id, target_conns, MAX_SAFE_WORKERS);
        target_conns = MAX_SAFE_WORKERS;
    }
    if (!accept_ranges || total_size < (16 * 1024 * 1024) || target_conns <= 1) {
        run_download_single(id, tmpl, url, dir, name, referer, total_size, accept_ranges);
        sceHttp2DeleteTemplate(tmpl);
        return;
    }

    char final_path[MAX_PATH_LEN + MAX_NAME_LEN + 8];
    char part_path[MAX_PATH_LEN + MAX_NAME_LEN + 16];
    snprintf(final_path, sizeof(final_path), "%s/%s", dir, name);
    snprintf(part_path, sizeof(part_path), "%s.flowpart", final_path);

    MultiCtx *ctx = (MultiCtx *)calloc(1, sizeof(MultiCtx));
    if (!ctx) {
        sceHttp2DeleteTemplate(tmpl);
        set_item_error(id, "Memoria insuficiente.");
        return;
    }
    ctx->dl_id = id;
    ctx->tmpl = tmpl;
    strncpy(ctx->url, url, sizeof(ctx->url) - 1);
    strncpy(ctx->referer, referer, sizeof(ctx->referer) - 1);
    pthread_mutex_init(&ctx->write_mtx, NULL);

    bool resumed = (seg_state_load(id, &ctx->seg, total_size) == 0);
    if (!resumed) {
        ctx->seg.total_size = total_size;
        ctx->seg.num_segs = target_conns;
        int64_t chunk = total_size / target_conns;
        for (int i = 0; i < target_conns; i++) {
            ctx->seg.start[i] = (int64_t)i * chunk;
            ctx->seg.end[i] = (i == target_conns - 1) ? (total_size - 1) : (((int64_t)(i + 1) * chunk) - 1);
            ctx->seg.done[i] = 0;
        }
    }
    int nsegs = ctx->seg.num_segs;

    ctx->fd = open(part_path, O_WRONLY | O_CREAT, 0666);
    if (ctx->fd < 0) {
        pthread_mutex_destroy(&ctx->write_mtx);
        free(ctx);
        sceHttp2DeleteTemplate(tmpl);
        char em[160];
        snprintf(em, sizeof(em), "Erro ao abrir arquivo em %s (errno %d).", dir, errno);
        set_item_error(id, em);
        return;
    }

    int64_t initial_done = 0;
    for (int i = 0; i < nsegs; i++) initial_done += ctx->seg.done[i];

    pthread_mutex_lock(&g_mutex);
    idx = find_item_idx_locked(id);
    if (idx >= 0) {
        g_items[idx].state = DL_STATE_DOWNLOADING;
        g_items[idx].active_conns = nsegs;
        g_items[idx].downloaded = initial_done;
        g_items[idx].has_segments = true;
        queue_save_locked();
        ps5_notify("FlowDL: baixando", g_items[idx].name);
    }
    pthread_mutex_unlock(&g_mutex);

    log_msg("dl", "#%d MULTI START (%d conns, %s) -> %s (size=%lld, resumed=%lld)",
            id, nsegs, is_usb_path(dir) ? "USB-buffered" : "SSD",
            final_path, (long long)total_size, (long long)initial_done);

    pthread_t threads[MAX_CONNS];
    int spawned = 0;
    ctx->running_workers = nsegs;
    for (int i = 0; i < nsegs; i++) {
        WorkerArg *wa = (WorkerArg *)malloc(sizeof(WorkerArg));
        if (!wa) {
            pthread_mutex_lock(&ctx->write_mtx);
            ctx->running_workers--;
            pthread_mutex_unlock(&ctx->write_mtx);
            continue;
        }
        wa->ctx = ctx;
        wa->widx = i;
        pthread_attr_t wattr;
        pthread_attr_init(&wattr);
        pthread_attr_setstacksize(&wattr, 128 * 1024);
        if (pthread_create(&threads[spawned], &wattr, segment_worker, wa) == 0) {
            spawned++;
        } else {
            free(wa);
            pthread_mutex_lock(&ctx->write_mtx);
            ctx->running_workers--;
            pthread_mutex_unlock(&ctx->write_mtx);
        }
        pthread_attr_destroy(&wattr);
    }

    /* Monitor loop for live speed, ETA, and periodic state persistence */
    uint64_t t_last_speed = now_mono_ms();
    uint64_t t_last_save = now_mono_ms();
    int64_t prev_done = initial_done;

    for (;;) {
        usleep(250 * 1000);
        int64_t sum_done = 0;
        int rw = 0;
        pthread_mutex_lock(&ctx->write_mtx);
        for (int i = 0; i < nsegs; i++) sum_done += ctx->seg.done[i];
        rw = ctx->running_workers;
        pthread_mutex_unlock(&ctx->write_mtx);

        uint64_t now = now_mono_ms();
        if (now - t_last_speed >= 500) {
            double dt = (double)(now - t_last_speed) / 1000.0;
            double spd = (dt > 0.0 && sum_done >= prev_done) ? ((double)(sum_done - prev_done) / dt) : 0.0;
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            if (idx >= 0) {
                g_items[idx].downloaded = sum_done;
                g_items[idx].speed_bps = spd;
                g_items[idx].active_conns = rw;
                g_items[idx].updated_at = now_epoch_sec();
            }
            pthread_mutex_unlock(&g_mutex);
            prev_done = sum_done;
            t_last_speed = now;
        }
        if (now - t_last_save >= 4000) {
            pthread_mutex_lock(&ctx->write_mtx);
            seg_state_save(id, &ctx->seg);
            pthread_mutex_unlock(&ctx->write_mtx);
            pthread_mutex_lock(&g_mutex);
            queue_save_locked();
            pthread_mutex_unlock(&g_mutex);
            t_last_save = now;
        }
        if (rw <= 0) break;
    }

    for (int i = 0; i < spawned; i++) {
        pthread_join(threads[i], NULL);
    }

    fsync(ctx->fd);
    close(ctx->fd);

    int64_t final_done = 0;
    for (int i = 0; i < nsegs; i++) final_done += ctx->seg.done[i];
    seg_state_save(id, &ctx->seg);

    pthread_mutex_lock(&g_mutex);
    idx = find_item_idx_locked(id);
    if (idx >= 0) {
        DownloadItem *it3 = &g_items[idx];
        init_item_reqs(it3);
        it3->active_conns = 0;
        it3->speed_bps = 0;
        it3->downloaded = final_done;
        it3->updated_at = now_epoch_sec();

        if (it3->cancel_req) {
            seg_state_remove(id);
            if (it3->delete_file_req) unlink(part_path);
            for (int i = idx; i < g_item_count - 1; i++) g_items[i] = g_items[i + 1];
            g_item_count--;
            queue_save_locked();
            log_msg("dl", "#%d CANCELLED cleanly (%d workers joined)", id, spawned);
        } else if (it3->pause_req || !g_running) {
            it3->state = DL_STATE_PAUSED;
            it3->pause_req = 0;
            queue_save_locked();
            log_msg("dl", "#%d PAUSED cleanly at %lld / %lld bytes",
                    id, (long long)final_done, (long long)total_size);
        } else if (ctx->any_error) {
            it3->state = DL_STATE_ERROR;
            strncpy(it3->error, ctx->first_err, sizeof(it3->error) - 1);
            queue_save_locked();
            ps5_notify("FlowDL: erro no download", it3->name);
            log_msg("dl", "#%d ERROR: %s", id, ctx->first_err);
        } else if (final_done >= total_size) {
            if (rename(part_path, final_path) == 0) {
                seg_state_remove(id);
                it3->state = DL_STATE_DONE;
                queue_save_locked();
                ps5_notify("FlowDL: concluido", it3->name);
                log_msg("dl", "#%d DONE -> %s (%lld bytes, %d conns)",
                        id, final_path, (long long)final_done, nsegs);
            } else {
                it3->state = DL_STATE_ERROR;
                snprintf(it3->error, sizeof(it3->error), "Falha ao renomear arquivo final (errno %d).", errno);
                queue_save_locked();
            }
        } else {
            it3->state = DL_STATE_ERROR;
            snprintf(it3->error, sizeof(it3->error), "Download incompleto (%lld / %lld bytes).",
                     (long long)final_done, (long long)total_size);
            queue_save_locked();
        }
    }
    pthread_mutex_unlock(&g_mutex);

    pthread_mutex_destroy(&ctx->write_mtx);
    free(ctx);
    sceHttp2DeleteTemplate(tmpl);
}

void *engine_worker_thread(void *arg) {
    (void)arg;
    log_msg("worker", "download worker started (max %d conns)", MAX_CONNS);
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
            run_download_item(next_id);
            g_active_dl_id = -1;
        } else {
            usleep(250 * 1000);
        }
    }
    log_msg("worker", "download worker stopped");
    return NULL;
}
