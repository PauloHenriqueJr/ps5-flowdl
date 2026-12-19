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

/* Sony libSceNet / libSceSsl / libSceHttp prototypes */
int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
int sceNetPoolDestroy(int memid);
int sceNetSetsockopt(int s, int level, int optname, const void *optval, unsigned int optlen);

int sceSslInit(size_t poolSize);
int sceSslTerm(int libsslCtxId);

int sceHttpInit(int libnetMemId, int libsslCtxId, size_t poolSize);
int sceHttpTerm(int libhttpCtxId);
int sceHttpCreateTemplate(int libhttpCtxId, const char *userAgent, int httpVer, int autoProxyConf);
int sceHttpDeleteTemplate(int tmplId);
int sceHttpSetConnectTimeOut(int id, unsigned int usec);
int sceHttpSetRecvTimeOut(int id, unsigned int usec);
int sceHttpSetSendTimeOut(int id, unsigned int usec);
int sceHttpSetResolveTimeOut(int id, unsigned int usec);
int sceHttpSetAutoRedirect(int id, int isEnable);
int sceHttpSetRecvBlockSize(int id, unsigned int size);
int sceHttpSetAcceptEncodingGZIPEnabled(int id, int isEnable);
int sceHttpCreateConnectionWithURL(int tmplId, const char *url, int isKeepalive);
int sceHttpDeleteConnection(int connId);
int sceHttpCreateRequestWithURL(int connId, int method, const char *url, uint64_t contentLength);
int sceHttpDeleteRequest(int reqId);
int sceHttpAddRequestHeader(int id, const char *name, const char *value, uint32_t mode);
int sceHttpSendRequest(int reqId, const void *postData, size_t size);
int sceHttpAbortRequestForce(int reqId);
int sceHttpGetStatusCode(int reqId, int *statusCode);
int sceHttpGetResponseContentLength(int reqId, int *result, uint64_t *contentLength);
int sceHttpGetAllResponseHeaders(int reqId, char **header, size_t *headerSize);
int sceHttpReadData(int reqId, void *data, size_t size);

typedef int (*SceHttpsCallback)(int libsslCtxId, unsigned int verifyErr, void *const sslCert[], int certNum, void *userArg);
int sceHttpsSetSslCallback(int id, SceHttpsCallback cb, void *userArg);
int sceHttpsDisableOption(int id, unsigned int sslFlags);

#define SCE_HTTP_METHOD_GET            0
#define SCE_HTTP_METHOD_HEAD           2
#define SCE_HTTP_VERSION_1_1           2
#define SCE_HTTP_HEADER_OVERWRITE      0
#define SCE_HTTP_CONTENTLEN_EXIST      0
#define SCE_HTTPS_FLAG_SERVER_VERIFY   0x01
#define SCE_HTTPS_FLAG_CLIENT_VERIFY   0x02
#define SCE_HTTPS_FLAG_CN_CHECK        0x04
#define SCE_HTTPS_FLAG_NOT_AFTER_CHECK 0x08
#define SCE_HTTPS_FLAG_NOT_BEFORE_CHECK 0x10

#define FLOWDL_USER_AGENT "Mozilla/5.0 (PlayStation; PlayStation 5/13.60) FlowDL/1.0"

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
    g_net_mem_id = sceNetPoolCreate("flowdl_net", 4 * 1024 * 1024, 0);
    if (g_net_mem_id < 0) {
        log_msg("engine", "sceNetPoolCreate failed: 0x%x", g_net_mem_id);
        return -1;
    }
    g_ssl_ctx_id = sceSslInit(8 * 1024 * 1024);
    if (g_ssl_ctx_id < 0) {
        log_msg("engine", "sceSslInit failed: 0x%x", g_ssl_ctx_id);
        return -1;
    }
    g_http_ctx_id = sceHttpInit(g_net_mem_id, g_ssl_ctx_id, 4 * 1024 * 1024);
    if (g_http_ctx_id < 0) {
        log_msg("engine", "sceHttpInit failed: 0x%x", g_http_ctx_id);
        return -1;
    }
    log_msg("engine", "HTTP/SSL engine ready (net=%d ssl=%d http=%d)",
            g_net_mem_id, g_ssl_ctx_id, g_http_ctx_id);
    return 0;
}

void engine_term(void) {
    if (g_http_ctx_id >= 0) {
        sceHttpTerm(g_http_ctx_id);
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
    g_settings.default_conns_internal = 4;
    g_settings.default_conns_usb = 1;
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
    int ci = json_get_int(raw, "default_conns_internal", 4);
    int cu = json_get_int(raw, "default_conns_usb", 1);
    g_settings.default_conns_internal = (ci < 1) ? 1 : (ci > 8 ? 8 : ci);
    g_settings.default_conns_usb = (cu < 1) ? 1 : (cu > 2 ? 2 : cu);
    g_settings.default_insecure = json_get_bool(raw, "default_insecure", true);
    g_settings.auto_resume_on_start = json_get_bool(raw, "auto_resume_on_start", false);
    g_settings.notify_toast = json_get_bool(raw, "notify_toast", true);
    free(raw);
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
            it->active_req_id = -1;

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
    it->requested_conns = (conns < 0) ? 0 : (conns > 8 ? 8 : conns);
    it->insecure = insecure;
    it->state = DL_STATE_QUEUED;
    it->total_size = -1;
    it->downloaded = 0;
    it->active_req_id = -1;
    it->created_at = now_epoch_sec();
    it->updated_at = it->created_at;

    int id = it->id;
    queue_save_locked();
    pthread_mutex_unlock(&g_mutex);

    log_msg("queue", "added #%d -> %s/%s (usb=%d, conns=%d)",
            id, it->dir, it->name, it->is_usb ? 1 : 0, it->requested_conns);
    return id;
}

int engine_pause_download(int id) {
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
        it->updated_at = now_epoch_sec();
        queue_save_locked();
        pthread_mutex_unlock(&g_mutex);
        log_msg("dl", "#%d paused from queue", id);
        return 0;
    }
    if (it->state == DL_STATE_DOWNLOADING || it->state == DL_STATE_PROBING) {
        it->pause_req = 1;
        int req_id = it->active_req_id;
        pthread_mutex_unlock(&g_mutex);
        if (req_id >= 0) {
            sceHttpAbortRequestForce(req_id);
        }
        log_msg("dl", "#%d instant pause requested (req=%d)", id, req_id);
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

int engine_delete_download(int id, bool delete_file) {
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
        int req_id = it->active_req_id;
        pthread_mutex_unlock(&g_mutex);
        if (req_id >= 0) {
            sceHttpAbortRequestForce(req_id);
        }
        log_msg("dl", "#%d instant cancel requested (req=%d, rm=%d)", id, req_id, delete_file ? 1 : 0);
        return 0;
    }
    char path[MAX_PATH_LEN + MAX_NAME_LEN + 8];
    char part[MAX_PATH_LEN + MAX_NAME_LEN + 16];
    item_build_filepath(it, path, sizeof(path));
    snprintf(part, sizeof(part), "%s.flowpart", path);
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

/* Case-insensitive header extractor */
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

static void set_item_error(int id, const char *msg) {
    pthread_mutex_lock(&g_mutex);
    int idx = find_item_idx_locked(id);
    if (idx >= 0) {
        DownloadItem *it = &g_items[idx];
        it->state = DL_STATE_ERROR;
        it->speed_bps = 0;
        it->active_req_id = -1;
        strncpy(it->error, msg, sizeof(it->error) - 1);
        it->updated_at = now_epoch_sec();
        queue_save_locked();
        ps5_notify("FlowDL: erro no download", it->name);
    }
    pthread_mutex_unlock(&g_mutex);
    log_msg("dl", "#%d ERROR: %s", id, msg);
}

static void run_download_sequential(int id) {
    char url[MAX_URL_LEN];
    char dir[MAX_PATH_LEN];
    char name[MAX_NAME_LEN];
    char referer[MAX_REFERER_LEN];
    bool insecure = true;
    int64_t resume_offset = 0;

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
    it->active_conns = 1;
    it->is_usb = is_usb_path(it->dir);
    strncpy(url, it->resolved_url[0] ? it->resolved_url : it->url, sizeof(url) - 1);
    url[sizeof(url) - 1] = '\0';
    strncpy(dir, it->dir, sizeof(dir) - 1);
    strncpy(name, it->name, sizeof(name) - 1);
    strncpy(referer, it->referer, sizeof(referer) - 1);
    insecure = it->insecure;
    resume_offset = it->downloaded;
    pthread_mutex_unlock(&g_mutex);

    ensure_dir_recursive(dir);

    char final_path[MAX_PATH_LEN + MAX_NAME_LEN + 8];
    char part_path[MAX_PATH_LEN + MAX_NAME_LEN + 16];
    snprintf(final_path, sizeof(final_path), "%s/%s", dir, name);
    snprintf(part_path, sizeof(part_path), "%s.flowpart", final_path);

    /* Trust on-disk partial size if it exists */
    struct stat st;
    if (stat(part_path, &st) == 0 && st.st_size >= 0) {
        resume_offset = (int64_t)st.st_size;
    } else {
        resume_offset = 0;
    }

    int tmpl = sceHttpCreateTemplate(g_http_ctx_id, FLOWDL_USER_AGENT, SCE_HTTP_VERSION_1_1, 0);
    if (tmpl < 0) {
        set_item_error(id, "Falha ao criar template HTTP no PS5.");
        return;
    }
    sceHttpSetAutoRedirect(tmpl, 0); /* handle manually */
    sceHttpSetResolveTimeOut(tmpl, 10 * 1000000U);
    sceHttpSetConnectTimeOut(tmpl, 12 * 1000000U);
    sceHttpSetSendTimeOut(tmpl, 12 * 1000000U);
    sceHttpSetRecvTimeOut(tmpl, 15 * 1000000U);
    sceHttpSetRecvBlockSize(tmpl, RECV_CHUNK_SIZE);
    sceHttpSetAcceptEncodingGZIPEnabled(tmpl, 0);
    if (insecure) {
        sceHttpsDisableOption(tmpl,
            SCE_HTTPS_FLAG_SERVER_VERIFY |
            SCE_HTTPS_FLAG_CN_CHECK |
            SCE_HTTPS_FLAG_NOT_AFTER_CHECK |
            SCE_HTTPS_FLAG_NOT_BEFORE_CHECK);
        sceHttpsSetSslCallback(tmpl, ssl_verify_allow_all, NULL);
    }

    int conn = -1, req = -1;
    int status = 0;
    char *headers = NULL;
    size_t headers_len = 0;
    bool ok_open = false;

    for (int hop = 0; hop < MAX_REDIR_HOPS; hop++) {
        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        int stop = (idx < 0 || g_items[idx].pause_req || g_items[idx].cancel_req);
        pthread_mutex_unlock(&g_mutex);
        if (stop) break;

        if (req >= 0) { sceHttpDeleteRequest(req); req = -1; }
        if (conn >= 0) { sceHttpDeleteConnection(conn); conn = -1; }

        conn = sceHttpCreateConnectionWithURL(tmpl, url, 0);
        if (conn < 0) {
            char em[128];
            snprintf(em, sizeof(em), "Falha ao conectar (0x%08x).", (unsigned)conn);
            set_item_error(id, em);
            goto cleanup;
        }
        req = sceHttpCreateRequestWithURL(conn, SCE_HTTP_METHOD_GET, url, 0);
        if (req < 0) {
            char em[128];
            snprintf(em, sizeof(em), "Falha ao criar requisicao (0x%08x).", (unsigned)req);
            set_item_error(id, em);
            goto cleanup;
        }
        if (referer[0]) {
            sceHttpAddRequestHeader(req, "Referer", referer, SCE_HTTP_HEADER_OVERWRITE);
        }
        sceHttpAddRequestHeader(req, "Accept", "*/*", SCE_HTTP_HEADER_OVERWRITE);
        if (resume_offset > 0) {
            char rhdr[64];
            snprintf(rhdr, sizeof(rhdr), "bytes=%lld-", (long long)resume_offset);
            sceHttpAddRequestHeader(req, "Range", rhdr, SCE_HTTP_HEADER_OVERWRITE);
        }

        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        if (idx >= 0) g_items[idx].active_req_id = req;
        pthread_mutex_unlock(&g_mutex);

        int sr = sceHttpSendRequest(req, NULL, 0);
        if (sr < 0) {
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            bool user_stop = (idx >= 0 && (g_items[idx].pause_req || g_items[idx].cancel_req));
            pthread_mutex_unlock(&g_mutex);
            if (!user_stop) {
                char em[160];
                snprintf(em, sizeof(em), "Erro de rede/SSL ao enviar requisicao (0x%08x).", (unsigned)sr);
                set_item_error(id, em);
            }
            goto cleanup;
        }

        if (sceHttpGetStatusCode(req, &status) < 0) {
            set_item_error(id, "Nao foi possivel ler o status HTTP.");
            goto cleanup;
        }

        headers = NULL;
        headers_len = 0;
        sceHttpGetAllResponseHeaders(req, &headers, &headers_len);

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            char loc[MAX_URL_LEN];
            if (get_header_value(headers, headers_len, "Location", loc, sizeof(loc)) && loc[0]) {
                char next_url[MAX_URL_LEN];
                resolve_relative_url(url, loc, next_url, sizeof(next_url));
                log_msg("dl", "#%d HTTP %d redirect -> %s", id, status, next_url);
                strncpy(url, next_url, sizeof(url) - 1);
                url[sizeof(url) - 1] = '\0';
                continue;
            }
            set_item_error(id, "Redirecionamento sem cabecalho Location.");
            goto cleanup;
        }

        if (status == 416 && resume_offset > 0) {
            /* Range not satisfiable: restart from 0 */
            log_msg("dl", "#%d HTTP 416 on resume offset %lld, restarting from 0", id, (long long)resume_offset);
            resume_offset = 0;
            continue;
        }

        if (status != 200 && status != 206) {
            char em[160];
            snprintf(em, sizeof(em), "Servidor respondeu HTTP %d.", status);
            set_item_error(id, em);
            goto cleanup;
        }
        ok_open = true;
        break;
    }

    if (!ok_open) {
        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        bool user_stop = (idx >= 0 && (g_items[idx].pause_req || g_items[idx].cancel_req));
        pthread_mutex_unlock(&g_mutex);
        if (!user_stop) {
            set_item_error(id, "Muitos redirecionamentos HTTP.");
        }
        goto cleanup;
    }

    /* Parse metadata headers */
    char ct[128] = "", cd[512] = "", ar[64] = "", etag[128] = "", cr[128] = "";
    get_header_value(headers, headers_len, "Content-Type", ct, sizeof(ct));
    get_header_value(headers, headers_len, "Content-Disposition", cd, sizeof(cd));
    get_header_value(headers, headers_len, "Accept-Ranges", ar, sizeof(ar));
    get_header_value(headers, headers_len, "ETag", etag, sizeof(etag));
    get_header_value(headers, headers_len, "Content-Range", cr, sizeof(cr));

    /* Reject web pages instead of hanging/saving HTML garbage */
    if (strncasecmp(ct, "text/html", 9) == 0) {
        set_item_error(id, "O link abriu uma pagina HTML, nao um arquivo direto.");
        goto cleanup;
    }

    int cl_res = -1;
    uint64_t cl_val = 0;
    int64_t total_size = -1;
    if (sceHttpGetResponseContentLength(req, &cl_res, &cl_val) == 0 && cl_res == SCE_HTTP_CONTENTLEN_EXIST) {
        if (status == 206) {
            const char *slash = strchr(cr, '/');
            if (slash && isdigit((unsigned char)slash[1])) {
                total_size = strtoll(slash + 1, NULL, 10);
            } else {
                total_size = resume_offset + (int64_t)cl_val;
            }
        } else {
            total_size = (int64_t)cl_val;
        }
    } else if (cr[0]) {
        const char *slash = strchr(cr, '/');
        if (slash && isdigit((unsigned char)slash[1])) {
            total_size = strtoll(slash + 1, NULL, 10);
        }
    }

    /* If server ignored Range and returned 200, restart from 0 */
    if (status == 200 && resume_offset > 0) {
        resume_offset = 0;
    }

    /* Update filename from Content-Disposition if current looks generic */
    char cd_name[MAX_NAME_LEN];
    extract_filename_from_cd(cd, cd_name, sizeof(cd_name));
    if (cd_name[0] && (strncmp(name, "flowdl_", 7) == 0 || strchr(name, '.') == NULL)) {
        strncpy(name, cd_name, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
        snprintf(final_path, sizeof(final_path), "%s/%s", dir, name);
        snprintf(part_path, sizeof(part_path), "%s.flowpart", final_path);
    }

    /* Free space verification */
    int64_t disk_free = 0;
    if (total_size > 0 && get_disk_space(dir, NULL, &disk_free) == 0) {
        int64_t remaining = total_size - resume_offset;
        if (remaining > disk_free) {
            char em[160];
            snprintf(em, sizeof(em), "Espaco insuficiente em %s (livre: %.1f GB).",
                     dir, (double)disk_free / (1024.0 * 1024.0 * 1024.0));
            set_item_error(id, em);
            goto cleanup;
        }
    }

    /* Open output file for sequential append/write */
    int fd = open(part_path, O_WRONLY | O_CREAT | (resume_offset > 0 ? 0 : O_TRUNC), 0666);
    if (fd < 0) {
        char em[160];
        snprintf(em, sizeof(em), "Erro ao abrir arquivo em %s (errno %d).", dir, errno);
        set_item_error(id, em);
        goto cleanup;
    }
    if (resume_offset > 0) {
        if (lseek(fd, (off_t)resume_offset, SEEK_SET) < 0) {
            close(fd);
            set_item_error(id, "Falha ao posicionar ponteiro para retomar download.");
            goto cleanup;
        }
    }

    /* Allocate 2 MB write buffer (huge win for USB/exFAT stability) */
    unsigned char *io_buf = (unsigned char *)malloc(IO_BUF_SIZE);
    unsigned char *recv_buf = (unsigned char *)malloc(RECV_CHUNK_SIZE);
    if (!io_buf || !recv_buf) {
        free(io_buf);
        free(recv_buf);
        close(fd);
        set_item_error(id, "Memoria insuficiente para buffers de download.");
        goto cleanup;
    }

    pthread_mutex_lock(&g_mutex);
    idx = find_item_idx_locked(id);
    if (idx >= 0) {
        DownloadItem *it2 = &g_items[idx];
        it2->state = DL_STATE_DOWNLOADING;
        strncpy(it2->resolved_url, url, sizeof(it2->resolved_url) - 1);
        strncpy(it2->name, name, sizeof(it2->name) - 1);
        strncpy(it2->content_type, ct, sizeof(it2->content_type) - 1);
        strncpy(it2->etag, etag, sizeof(it2->etag) - 1);
        it2->accept_ranges = (strncasecmp(ar, "bytes", 5) == 0 || status == 206);
        it2->total_size = total_size;
        it2->downloaded = resume_offset;
        it2->updated_at = now_epoch_sec();
        queue_save_locked();
        ps5_notify("FlowDL: baixando", it2->name);
    }
    pthread_mutex_unlock(&g_mutex);

    log_msg("dl", "#%d START HTTP %d -> %s (size=%lld, resume=%lld, usb=%d)",
            id, status, final_path, (long long)total_size, (long long)resume_offset,
            is_usb_path(dir) ? 1 : 0);

    size_t io_used = 0;
    int64_t total_written = resume_offset;
    uint64_t t_last_speed = now_mono_ms();
    int64_t bytes_since_speed = 0;
    uint64_t t_last_save = now_mono_ms();
    bool write_failed = false;

    for (;;) {
        pthread_mutex_lock(&g_mutex);
        idx = find_item_idx_locked(id);
        int pause_f = (idx >= 0) ? g_items[idx].pause_req : 0;
        int cancel_f = (idx >= 0) ? g_items[idx].cancel_req : 1;
        pthread_mutex_unlock(&g_mutex);
        if (pause_f || cancel_f || !g_running) {
            break;
        }

        int n = sceHttpReadData(req, recv_buf, RECV_CHUNK_SIZE);
        if (n < 0) {
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            bool user_stop = (idx >= 0 && (g_items[idx].pause_req || g_items[idx].cancel_req));
            pthread_mutex_unlock(&g_mutex);
            if (!user_stop && g_running) {
                char em[160];
                snprintf(em, sizeof(em), "Leitura interrompida (0x%08x).", (unsigned)n);
                set_item_error(id, em);
                write_failed = true;
            }
            break;
        }
        if (n == 0) {
            break; /* EOF */
        }

        /* Copy into 2 MB sequential write buffer */
        if (io_used + (size_t)n > IO_BUF_SIZE) {
            size_t w = 0;
            while (w < io_used) {
                ssize_t wn = write(fd, io_buf + w, io_used - w);
                if (wn <= 0) {
                    write_failed = true;
                    break;
                }
                w += (size_t)wn;
            }
            if (write_failed) {
                set_item_error(id, "Erro de escrita em disco (verifique o USB/espaco).");
                break;
            }
            total_written += (int64_t)io_used;
            io_used = 0;
        }
        memcpy(io_buf + io_used, recv_buf, (size_t)n);
        io_used += (size_t)n;
        bytes_since_speed += (int64_t)n;

        uint64_t now = now_mono_ms();
        if (now - t_last_speed >= 500) {
            double dt = (double)(now - t_last_speed) / 1000.0;
            double spd = (dt > 0.0) ? ((double)bytes_since_speed / dt) : 0.0;
            pthread_mutex_lock(&g_mutex);
            idx = find_item_idx_locked(id);
            if (idx >= 0) {
                g_items[idx].downloaded = total_written + (int64_t)io_used;
                g_items[idx].speed_bps = spd;
                g_items[idx].updated_at = now_epoch_sec();
            }
            pthread_mutex_unlock(&g_mutex);
            bytes_since_speed = 0;
            t_last_speed = now;
        }
        if (now - t_last_save >= 5000) {
            pthread_mutex_lock(&g_mutex);
            queue_save_locked();
            pthread_mutex_unlock(&g_mutex);
            t_last_save = now;
        }
    }

    /* Flush remaining buffered bytes cleanly */
    if (!write_failed && io_used > 0) {
        size_t w = 0;
        while (w < io_used) {
            ssize_t wn = write(fd, io_buf + w, io_used - w);
            if (wn <= 0) {
                write_failed = true;
                break;
            }
            w += (size_t)wn;
        }
        if (!write_failed) {
            total_written += (int64_t)io_used;
        }
    }
    fsync(fd);
    close(fd);
    free(io_buf);
    free(recv_buf);

    /* Finalize state */
    pthread_mutex_lock(&g_mutex);
    idx = find_item_idx_locked(id);
    if (idx >= 0) {
        DownloadItem *it3 = &g_items[idx];
        it3->active_req_id = -1;
        it3->speed_bps = 0;
        it3->downloaded = total_written;
        it3->updated_at = now_epoch_sec();

        if (it3->cancel_req) {
            bool rm = (it3->delete_file_req != 0);
            if (rm) unlink(part_path);
            for (int i = idx; i < g_item_count - 1; i++) {
                g_items[i] = g_items[i + 1];
            }
            g_item_count--;
            queue_save_locked();
            log_msg("dl", "#%d CANCELLED cleanly (rm=%d)", id, rm ? 1 : 0);
        } else if (it3->pause_req || !g_running) {
            it3->state = DL_STATE_PAUSED;
            it3->pause_req = 0;
            queue_save_locked();
            log_msg("dl", "#%d PAUSED cleanly at %lld bytes", id, (long long)total_written);
        } else if (!write_failed && (total_size < 0 || total_written >= total_size)) {
            if (rename(part_path, final_path) == 0) {
                it3->state = DL_STATE_DONE;
                if (it3->total_size < 0) it3->total_size = total_written;
                queue_save_locked();
                ps5_notify("FlowDL: concluido", it3->name);
                log_msg("dl", "#%d DONE -> %s (%lld bytes)", id, final_path, (long long)total_written);
            } else {
                it3->state = DL_STATE_ERROR;
                snprintf(it3->error, sizeof(it3->error), "Falha ao renomear arquivo final (errno %d).", errno);
                queue_save_locked();
            }
        } else if (!write_failed && it3->state != DL_STATE_ERROR) {
            it3->state = DL_STATE_ERROR;
            snprintf(it3->error, sizeof(it3->error), "Download incompleto (%lld / %lld bytes).",
                     (long long)total_written, (long long)total_size);
            queue_save_locked();
        }
    }
    pthread_mutex_unlock(&g_mutex);

cleanup:
    pthread_mutex_lock(&g_mutex);
    idx = find_item_idx_locked(id);
    if (idx >= 0) {
        g_items[idx].active_req_id = -1;
        g_items[idx].speed_bps = 0;
    }
    pthread_mutex_unlock(&g_mutex);

    if (req >= 0) sceHttpDeleteRequest(req);
    if (conn >= 0) sceHttpDeleteConnection(conn);
    if (tmpl >= 0) sceHttpDeleteTemplate(tmpl);
}

void *engine_worker_thread(void *arg) {
    (void)arg;
    log_msg("worker", "download worker started");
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
            run_download_sequential(next_id);
            g_active_dl_id = -1;
        } else {
            usleep(250 * 1000);
        }
    }
    log_msg("worker", "download worker stopped");
    return NULL;
}
