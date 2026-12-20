#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define SCE_NOTIFICATION_LOCAL_USER_ID_SYSTEM 0xFE
int sceNotificationSend(int userId, bool isLogged, const char *payload);

static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;

int64_t now_epoch_sec(void) {
    return (int64_t)time(NULL);
}

uint64_t now_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void log_msg(const char *tag, const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_t t = time(NULL);
    struct tm tm_buf;
    localtime_r(&t, &tm_buf);

    char line[1280];
    snprintf(line, sizeof(line), "[%02d:%02d:%02d] %-8s | %s\n",
             tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, tag, msg);

    pthread_mutex_lock(&g_log_mutex);
    FILE *fp = fopen(FLOWDL_LOG_FILE, "a");
    if (fp) {
        fputs(line, fp);
        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);
    }
    pthread_mutex_unlock(&g_log_mutex);
    printf("%s", line);
}

void ensure_dir_recursive(const char *path) {
    char tmp[MAX_PATH_LEN];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

int write_file_atomic(const char *path, const char *data, size_t len) {
    char tmp[MAX_PATH_LEN + 16];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, data + written, len - written);
        if (n <= 0) {
            close(fd);
            unlink(tmp);
            return -1;
        }
        written += (size_t)n;
    }
    fsync(fd);
    close(fd);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

char *read_file_alloc(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    if (sz < 0 || sz > 2 * 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    fseek(fp, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

bool is_usb_path(const char *path) {
    if (!path) return false;
    return strncmp(path, "/mnt/usb", 8) == 0 ||
           strncmp(path, "/usb", 4) == 0 ||
           strncmp(path, "/mnt/ext", 8) == 0;
}

int get_disk_space(const char *path, int64_t *total_bytes, int64_t *free_bytes) {
    struct statfs st;
    if (statfs(path, &st) != 0) {
        return -1;
    }
    if (total_bytes) *total_bytes = (int64_t)st.f_blocks * (int64_t)st.f_bsize;
    if (free_bytes)  *free_bytes  = (int64_t)st.f_bavail * (int64_t)st.f_bsize;
    return 0;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void url_decode(char *dst, const char *src, size_t dst_sz) {
    size_t i = 0;
    while (*src && i + 1 < dst_sz) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            int hi = hex_val(src[1]);
            int lo = hex_val(src[2]);
            dst[i++] = (char)((hi << 4) | lo);
            src += 3;
        } else if (*src == '+') {
            dst[i++] = ' ';
            src++;
        } else {
            dst[i++] = *src++;
        }
    }
    dst[i] = '\0';
}

void sanitize_filename(char *name) {
    if (!name || !name[0]) return;
    for (char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            *p = '_';
        }
    }
    size_t len = strlen(name);
    while (len > 0 && (name[len - 1] == ' ' || name[len - 1] == '.')) {
        name[--len] = '\0';
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || !name[0]) {
        strcpy(name, "download.bin");
    }
}

void extract_filename_from_url(const char *url, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!url || !url[0]) return;

    const char *rcd = strstr(url, "response-content-disposition=");
    if (rcd) {
        char enc[512];
        size_t j = 0;
        const char *p = rcd + strlen("response-content-disposition=");
        while (*p && *p != '&' && j + 1 < sizeof(enc)) {
            enc[j++] = *p++;
        }
        enc[j] = '\0';
        char dec[512];
        url_decode(dec, enc, sizeof(dec));
        extract_filename_from_cd(dec, out, out_sz);
        if (out[0]) return;
    }

    const char *q = strchr(url, '?');
    const char *end = q ? q : url + strlen(url);
    const char *slash = NULL;
    for (const char *p = end - 1; p >= url; p--) {
        if (*p == '/') {
            slash = p;
            break;
        }
    }
    if (slash && slash + 1 < end) {
        char raw[MAX_NAME_LEN];
        size_t len = (size_t)(end - (slash + 1));
        if (len >= sizeof(raw)) len = sizeof(raw) - 1;
        memcpy(raw, slash + 1, len);
        raw[len] = '\0';
        url_decode(out, raw, out_sz);
        sanitize_filename(out);
    }
}

void extract_filename_from_cd(const char *header_val, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!header_val) return;

    const char *p = strstr(header_val, "filename*=");
    if (!p) p = strstr(header_val, "FILENAME*=");
    if (p) {
        p += 10;
        const char *qq = strstr(p, "''");
        if (qq) p = qq + 2;
        char raw[MAX_NAME_LEN];
        size_t j = 0;
        while (*p && *p != ';' && *p != '\r' && *p != '\n' && j + 1 < sizeof(raw)) {
            if (*p != '"') raw[j++] = *p;
            p++;
        }
        raw[j] = '\0';
        url_decode(out, raw, out_sz);
        sanitize_filename(out);
        if (out[0]) return;
    }

    p = strstr(header_val, "filename=");
    if (!p) p = strstr(header_val, "FILENAME=");
    if (p) {
        p += 9;
        while (*p == ' ' || *p == '\t') p++;
        bool quoted = (*p == '"');
        if (quoted) p++;
        size_t j = 0;
        while (*p && j + 1 < out_sz) {
            if (quoted && *p == '"') break;
            if (!quoted && (*p == ';' || *p == '\r' || *p == '\n')) break;
            out[j++] = *p++;
        }
        out[j] = '\0';
        sanitize_filename(out);
    }
}

void json_escape(char *dst, size_t dst_sz, const char *src) {
    size_t j = 0;
    if (!src) {
        if (dst_sz > 0) dst[0] = '\0';
        return;
    }
    while (*src && j + 6 < dst_sz) {
        unsigned char c = (unsigned char)*src++;
        switch (c) {
            case '"':  dst[j++] = '\\'; dst[j++] = '"';  break;
            case '\\': dst[j++] = '\\'; dst[j++] = '\\'; break;
            case '\b': dst[j++] = '\\'; dst[j++] = 'b';  break;
            case '\f': dst[j++] = '\\'; dst[j++] = 'f';  break;
            case '\n': dst[j++] = '\\'; dst[j++] = 'n';  break;
            case '\r': dst[j++] = '\\'; dst[j++] = 'r';  break;
            case '\t': dst[j++] = '\\'; dst[j++] = 't';  break;
            default:
                if (c < 0x20) {
                    j += (size_t)snprintf(dst + j, dst_sz - j, "\\u%04x", c);
                } else {
                    dst[j++] = (char)c;
                }
                break;
        }
    }
    dst[j] = '\0';
}

static const char *find_json_key(const char *json, const char *key) {
    if (!json || !key) return NULL;
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

int json_get_string(const char *json, const char *key, char *out, size_t out_sz) {
    const char *p = find_json_key(json, key);
    if (!p || *p != '"') return -1;
    p++;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n':  out[j++] = '\n'; break;
                case 'r':  out[j++] = '\r'; break;
                case 't':  out[j++] = '\t'; break;
                case '"':  out[j++] = '"';  break;
                case '\\': out[j++] = '\\'; break;
                case '/':  out[j++] = '/';  break;
                default:   out[j++] = *p;   break;
            }
            p++;
        } else {
            out[j++] = *p++;
        }
    }
    out[j] = '\0';
    return 0;
}

int json_get_int(const char *json, const char *key, int default_val) {
    const char *p = find_json_key(json, key);
    if (!p) return default_val;
    return atoi(p);
}

int64_t json_get_int64(const char *json, const char *key, int64_t default_val) {
    const char *p = find_json_key(json, key);
    if (!p) return default_val;
    return strtoll(p, NULL, 10);
}

bool json_get_bool(const char *json, const char *key, bool default_val) {
    const char *p = find_json_key(json, key);
    if (!p) return default_val;
    if (strncmp(p, "true", 4) == 0 || *p == '1') return true;
    if (strncmp(p, "false", 5) == 0 || *p == '0') return false;
    return default_val;
}

void detect_local_ip(char *out, size_t out_sz) {
    strncpy(out, "127.0.0.1", out_sz - 1);
    out[out_sz - 1] = '\0';
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    dst.sin_addr.s_addr = htonl(0x08080808U); /* 8.8.8.8 without inet_pton */
    if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
        struct sockaddr_in local;
        socklen_t len = sizeof(local);
        if (getsockname(fd, (struct sockaddr *)&local, &len) == 0) {
            unsigned char *b = (unsigned char *)&local.sin_addr.s_addr;
            if (local.sin_addr.s_addr != 0) {
                snprintf(out, out_sz, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
            }
        }
    }
    close(fd);
}

void ps5_notify(const char *title, const char *body) {
    if (!g_settings.notify_toast) return;
    char t_esc[256], b_esc[512];
    json_escape(t_esc, sizeof(t_esc), title);
    json_escape(b_esc, sizeof(b_esc), body);

    char payload[1536];
    snprintf(payload, sizeof(payload),
        "{"
        "\"rawData\":{"
          "\"viewTemplateType\":\"InteractiveToastTemplateB\","
          "\"channelType\":\"Downloads\","
          "\"useCaseId\":\"IDC\","
          "\"toastOverwriteType\":\"No\","
          "\"isImmediate\":true,"
          "\"priority\":100,"
          "\"viewData\":{"
            "\"icon\":{\"type\":\"Predefined\",\"parameters\":{\"icon\":\"download\"}},"
            "\"message\":{\"body\":\"%s\"},"
            "\"subMessage\":{\"body\":\"%s\"}"
          "},"
          "\"platformViews\":{"
            "\"previewDisabled\":{"
              "\"viewData\":{"
                "\"icon\":{\"type\":\"Predefined\",\"parameters\":{\"icon\":\"download\"}},"
                "\"message\":{\"body\":\"%s\"}"
              "}"
            "}"
          "}"
        "},"
        "\"localNotificationId\":\"%lld\""
        "}",
        t_esc, b_esc, t_esc, (long long)(now_mono_ms() & 0x7fffffff));
    sceNotificationSend(SCE_NOTIFICATION_LOCAL_USER_ID_SYSTEM, true, payload);
}

const char *state_to_str(DlState st) {
    switch (st) {
        case DL_STATE_QUEUED:      return "queued";
        case DL_STATE_PROBING:     return "probing";
        case DL_STATE_DOWNLOADING: return "downloading";
        case DL_STATE_PAUSED:      return "paused";
        case DL_STATE_DONE:        return "done";
        case DL_STATE_ERROR:       return "error";
        case DL_STATE_CANCELLED:   return "cancelled";
        default:                   return "unknown";
    }
}

DlState str_to_state(const char *s) {
    if (!s) return DL_STATE_QUEUED;
    if (strcmp(s, "queued") == 0)      return DL_STATE_QUEUED;
    if (strcmp(s, "probing") == 0)     return DL_STATE_PROBING;
    if (strcmp(s, "downloading") == 0) return DL_STATE_DOWNLOADING;
    if (strcmp(s, "paused") == 0)      return DL_STATE_PAUSED;
    if (strcmp(s, "done") == 0)        return DL_STATE_DONE;
    if (strcmp(s, "error") == 0)       return DL_STATE_ERROR;
    if (strcmp(s, "cancelled") == 0)   return DL_STATE_CANCELLED;
    return DL_STATE_QUEUED;
}
