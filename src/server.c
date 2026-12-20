#include "common.h"
#include "web_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static void send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void send_http_response(int fd, int status, const char *status_text,
                               const char *content_type, const char *body, size_t body_len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type\r\n"
        "Connection: close\r\n\r\n",
        status, status_text, content_type, body_len);
    send_all(fd, hdr, (size_t)hlen);
    if (body && body_len > 0) {
        send_all(fd, body, body_len);
    }
}

static void send_json(int fd, int status, const char *json) {
    send_http_response(fd, status, status == 200 ? "OK" : "Error",
                       "application/json; charset=utf-8", json, strlen(json));
}

static void handle_get_status(int fd) {
    size_t cap = 65536;
    char *buf = (char *)malloc(cap);
    char *entry = (char *)malloc(8192);
    char *u = (char *)malloc(MAX_URL_LEN * 2);
    char *d = (char *)malloc(MAX_PATH_LEN * 2);
    char *nm = (char *)malloc(MAX_NAME_LEN * 2);
    char *err = (char *)malloc(MAX_ERR_LEN * 2);
    char *dir_esc = (char *)malloc(MAX_PATH_LEN * 2);
    if (!buf || !entry || !u || !d || !nm || !err || !dir_esc) {
        free(buf); free(entry); free(u); free(d); free(nm); free(err); free(dir_esc);
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }

    int64_t data_tot = 0, data_free = 0;
    int64_t usb0_tot = 0, usb0_free = 0;
    int64_t usb1_tot = 0, usb1_free = 0;
    bool has_data = (get_disk_space("/data", &data_tot, &data_free) == 0);
    bool has_usb0 = (get_disk_space("/mnt/usb0", &usb0_tot, &usb0_free) == 0);
    bool has_usb1 = (get_disk_space("/mnt/usb1", &usb1_tot, &usb1_free) == 0);

    pthread_mutex_lock(&g_mutex);
    json_escape(dir_esc, MAX_PATH_LEN * 2, g_settings.default_dir);

    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos,
        "{\"version\":\"%s\",\"ip\":\"%s\",\"port\":%d,\"active_id\":%d,"
        "\"settings\":{"
          "\"default_dir\":\"%s\","
          "\"default_conns_internal\":%d,"
          "\"default_conns_usb\":%d,"
          "\"default_insecure\":%s,"
          "\"auto_resume_on_start\":%s,"
          "\"notify_toast\":%s"
        "},"
        "\"storage\":[",
        FLOWDL_VERSION, g_local_ip, FLOWDL_PORT, (int)g_active_dl_id,
        dir_esc,
        g_settings.default_conns_internal,
        g_settings.default_conns_usb,
        g_settings.default_insecure ? "true" : "false",
        g_settings.auto_resume_on_start ? "true" : "false",
        g_settings.notify_toast ? "true" : "false");

    bool first_st = true;
    if (has_data) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "%s{\"path\":\"/data\",\"label\":\"SSD Interno (/data)\",\"usb\":false,\"total\":%lld,\"free\":%lld}",
            first_st ? "" : ",", (long long)data_tot, (long long)data_free);
        first_st = false;
    }
    if (has_usb0) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "%s{\"path\":\"/mnt/usb0\",\"label\":\"USB 0 (/mnt/usb0)\",\"usb\":true,\"total\":%lld,\"free\":%lld}",
            first_st ? "" : ",", (long long)usb0_tot, (long long)usb0_free);
        first_st = false;
    }
    if (has_usb1) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "%s{\"path\":\"/mnt/usb1\",\"label\":\"USB 1 (/mnt/usb1)\",\"usb\":true,\"total\":%lld,\"free\":%lld}",
            first_st ? "" : ",", (long long)usb1_tot, (long long)usb1_free);
        first_st = false;
    }

    pos += (size_t)snprintf(buf + pos, cap - pos, "],\"downloads\":[");
    for (int i = 0; i < g_item_count; i++) {
        DownloadItem *it = &g_items[i];
        json_escape(u, MAX_URL_LEN * 2, it->url);
        json_escape(d, MAX_PATH_LEN * 2, it->dir);
        json_escape(nm, MAX_NAME_LEN * 2, it->name);
        json_escape(err, MAX_ERR_LEN * 2, it->error);

        int elen = snprintf(entry, 8192,
            "%s{\"id\":%d,\"url\":\"%s\",\"dir\":\"%s\",\"name\":\"%s\","
            "\"error\":\"%s\",\"state\":\"%s\",\"is_usb\":%s,"
            "\"accept_ranges\":%s,\"conns\":%d,\"active_conns\":%d,"
            "\"total_size\":%lld,\"downloaded\":%lld,\"speed_bps\":%.1f,"
            "\"created_at\":%lld,\"updated_at\":%lld}",
            i > 0 ? "," : "", it->id, u, d, nm, err,
            state_to_str(it->state),
            it->is_usb ? "true" : "false",
            it->accept_ranges ? "true" : "false",
            it->requested_conns, it->active_conns,
            (long long)it->total_size, (long long)it->downloaded, it->speed_bps,
            (long long)it->created_at, (long long)it->updated_at);
        if (pos + (size_t)elen + 64 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        memcpy(buf + pos, entry, (size_t)elen);
        pos += (size_t)elen;
    }
    pos += (size_t)snprintf(buf + pos, cap - pos, "]}");
    pthread_mutex_unlock(&g_mutex);

    send_http_response(fd, 200, "OK", "application/json; charset=utf-8", buf, pos);
    free(buf); free(entry); free(u); free(d); free(nm); free(err); free(dir_esc);
}

static void handle_get_logs(int fd) {
    size_t len = 0;
    char *raw = read_file_alloc(FLOWDL_LOG_FILE, &len);
    if (!raw) {
        send_http_response(fd, 200, "OK", "text/plain; charset=utf-8", "", 0);
        return;
    }
    size_t start = (len > 16384) ? (len - 16384) : 0;
    send_http_response(fd, 200, "OK", "text/plain; charset=utf-8", raw + start, len - start);
    free(raw);
}

static void handle_get_files(int fd, const char *query) {
    char dir[MAX_PATH_LEN] = "/data";
    if (query) {
        const char *dp = strstr(query, "dir=");
        if (dp) {
            char enc[MAX_PATH_LEN];
            size_t j = 0;
            dp += 4;
            while (*dp && *dp != '&' && j + 1 < sizeof(enc)) enc[j++] = *dp++;
            enc[j] = '\0';
            url_decode(dir, enc, sizeof(dir));
        }
    }
    if (dir[0] != '/') strcpy(dir, "/data");

    DIR *d = opendir(dir);
    if (!d) {
        send_json(fd, 404, "{\"error\":\"Pasta nao encontrada\"}");
        return;
    }

    size_t cap = 65536;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        closedir(d);
        send_json(fd, 500, "{\"error\":\"oom\"}");
        return;
    }
    char dir_esc[MAX_PATH_LEN * 2];
    json_escape(dir_esc, sizeof(dir_esc), dir);
    size_t pos = (size_t)snprintf(buf, cap, "{\"dir\":\"%s\",\"entries\":[", dir_esc);
    bool first = true;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[MAX_PATH_LEN + MAX_NAME_LEN + 8];
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        char nm[MAX_NAME_LEN * 2];
        json_escape(nm, sizeof(nm), ent->d_name);
        char item[1024];
        int ilen = snprintf(item, sizeof(item),
            "%s{\"name\":\"%s\",\"is_dir\":%s,\"size\":%lld,\"mtime\":%lld}",
            first ? "" : ",", nm, S_ISDIR(st.st_mode) ? "true" : "false",
            (long long)st.st_size, (long long)st.st_mtime);
        first = false;
        if (pos + (size_t)ilen + 32 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        memcpy(buf + pos, item, (size_t)ilen);
        pos += (size_t)ilen;
    }
    closedir(d);
    pos += (size_t)snprintf(buf + pos, cap - pos, "]}");
    send_http_response(fd, 200, "OK", "application/json; charset=utf-8", buf, pos);
    free(buf);
}

static bool debrid_has_key_for(const char *provider) {
    if (!provider || !provider[0]) provider = g_debrid.active_provider;
    if (strcmp(provider, "realdebrid") == 0) return g_debrid.realdebrid_key[0] != '\0';
    if (strcmp(provider, "torbox") == 0)     return g_debrid.torbox_key[0] != '\0';
    if (strcmp(provider, "alldebrid") == 0)  return g_debrid.alldebrid_key[0] != '\0';
    if (strcmp(provider, "premiumize") == 0) return g_debrid.premiumize_key[0] != '\0';
    return false;
}

static void handle_post_download(int fd, const char *body) {
    char url[MAX_URL_LEN] = "";
    char dir[MAX_PATH_LEN] = "";
    char name[MAX_NAME_LEN] = "";
    char referer[MAX_REFERER_LEN] = "";
    char provider[32] = "";
    if (json_get_string(body, "url", url, sizeof(url)) != 0 || !url[0]) {
        send_json(fd, 400, "{\"error\":\"Informe uma URL valida (http:// ou https://).\"}");
        return;
    }
    json_get_string(body, "dir", dir, sizeof(dir));
    json_get_string(body, "name", name, sizeof(name));
    json_get_string(body, "referer", referer, sizeof(referer));
    json_get_string(body, "debrid_provider", provider, sizeof(provider));
    int conns = json_get_int(body, "conns", 0);
    bool insecure = json_get_bool(body, "insecure", g_settings.default_insecure);
    bool use_debrid = json_get_bool(body, "use_debrid", false);

    /* Opt-in Debrid: ONLY used if user checked the box AND saved an API key for the provider */
    if (use_debrid && debrid_has_key_for(provider)) {
        char out_url[MAX_URL_LEN] = "";
        char out_name[MAX_NAME_LEN] = "";
        char out_err[MAX_ERR_LEN] = "";
        if (debrid_unrestrict(provider, url, out_url, sizeof(out_url),
                              out_name, sizeof(out_name), out_err, sizeof(out_err)) != 0) {
            char eesc[MAX_ERR_LEN * 2], resp[1024];
            json_escape(eesc, sizeof(eesc), out_err[0] ? out_err : "Falha ao liberar link via Debrid.");
            snprintf(resp, sizeof(resp), "{\"error\":\"%s\"}", eesc);
            send_json(fd, 400, resp);
            return;
        }
        strncpy(url, out_url, sizeof(url) - 1);
        url[sizeof(url) - 1] = '\0';
        if (!name[0] && out_name[0]) {
            strncpy(name, out_name, sizeof(name) - 1);
            name[sizeof(name) - 1] = '\0';
        }
    }

    int id = engine_add_download(url, dir, name, referer, conns, insecure);
    if (id < 0) {
        send_json(fd, 400, "{\"error\":\"Nao foi possivel adicionar (URL invalida ou fila cheia).\"}");
        return;
    }
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"id\":%d}", id);
    send_json(fd, 200, resp);
}

static void handle_get_debrid(int fd) {
    char buf[512];
    pthread_mutex_lock(&g_mutex);
    snprintf(buf, sizeof(buf),
        "{\"active_provider\":\"%s\","
        "\"has_torbox\":%s,"
        "\"has_realdebrid\":%s,"
        "\"has_alldebrid\":%s,"
        "\"has_premiumize\":%s}",
        g_debrid.active_provider,
        g_debrid.torbox_key[0] ? "true" : "false",
        g_debrid.realdebrid_key[0] ? "true" : "false",
        g_debrid.alldebrid_key[0] ? "true" : "false",
        g_debrid.premiumize_key[0] ? "true" : "false");
    pthread_mutex_unlock(&g_mutex);
    send_json(fd, 200, buf);
}

static void handle_post_debrid(int fd, const char *body) {
    char val[256];
    pthread_mutex_lock(&g_mutex);
    if (json_get_string(body, "active_provider", val, sizeof(val)) == 0 && val[0]) {
        strncpy(g_debrid.active_provider, val, sizeof(g_debrid.active_provider) - 1);
    }
    if (json_get_string(body, "torbox_key", val, sizeof(val)) == 0) {
        strncpy(g_debrid.torbox_key, val, sizeof(g_debrid.torbox_key) - 1);
    }
    if (json_get_string(body, "realdebrid_key", val, sizeof(val)) == 0) {
        strncpy(g_debrid.realdebrid_key, val, sizeof(g_debrid.realdebrid_key) - 1);
    }
    if (json_get_string(body, "alldebrid_key", val, sizeof(val)) == 0) {
        strncpy(g_debrid.alldebrid_key, val, sizeof(g_debrid.alldebrid_key) - 1);
    }
    if (json_get_string(body, "premiumize_key", val, sizeof(val)) == 0) {
        strncpy(g_debrid.premiumize_key, val, sizeof(g_debrid.premiumize_key) - 1);
    }
    debrid_save();
    pthread_mutex_unlock(&g_mutex);
    send_json(fd, 200, "{\"ok\":true}");
}

static void handle_post_debrid_download(int fd, const char *body) {
    char provider[32] = "";
    char link[MAX_URL_LEN] = "";
    char dir[MAX_PATH_LEN] = "";
    char out_url[MAX_URL_LEN] = "";
    char out_name[MAX_NAME_LEN] = "";
    char out_err[MAX_ERR_LEN] = "";

    json_get_string(body, "provider", provider, sizeof(provider));
    if (json_get_string(body, "link", link, sizeof(link)) != 0 || !link[0]) {
        send_json(fd, 400, "{\"error\":\"Cole um link para converter via Debrid.\"}");
        return;
    }
    json_get_string(body, "dir", dir, sizeof(dir));
    int conns = json_get_int(body, "conns", 0);

    if (debrid_unrestrict(provider, link, out_url, sizeof(out_url),
                          out_name, sizeof(out_name), out_err, sizeof(out_err)) != 0) {
        char eesc[MAX_ERR_LEN * 2], resp[1024];
        json_escape(eesc, sizeof(eesc), out_err[0] ? out_err : "Falha no Debrid.");
        snprintf(resp, sizeof(resp), "{\"error\":\"%s\"}", eesc);
        send_json(fd, 400, resp);
        return;
    }
    int id = engine_add_download(out_url, dir, out_name, "", conns, true);
    if (id < 0) {
        send_json(fd, 400, "{\"error\":\"Link convertido, mas falhou ao adicionar na fila.\"}");
        return;
    }
    char resp[160];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"id\":%d}", id);
    send_json(fd, 200, resp);
}

static int ps5_open_browser(const char *url) {
    static void *user_lib = NULL;
    static void *sys_lib = NULL;
    if (!user_lib) user_lib = dlopen("libSceUserService.sprx", RTLD_NOW | RTLD_LOCAL);
    int (*init)(void *) = user_lib ? (int (*)(void *))dlsym(user_lib, "sceUserServiceInitialize") : NULL;
    int (*term)(void) = user_lib ? (int (*)(void))dlsym(user_lib, "sceUserServiceTerminate") : NULL;
    int (*launch)(const char *, void *) = (int (*)(const char *, void *))dlsym(RTLD_DEFAULT, "sceSystemServiceLaunchWebBrowser");
    if (!launch) {
        if (!sys_lib) sys_lib = dlopen("libSceSystemService.sprx", RTLD_NOW | RTLD_LOCAL);
        if (sys_lib) launch = (int (*)(const char *, void *))dlsym(sys_lib, "sceSystemServiceLaunchWebBrowser");
    }
    if (!launch) {
        log_msg("browser", "sceSystemServiceLaunchWebBrowser not found");
        return -1;
    }
    int a = init ? init(NULL) : -1;
    int b = launch(url, NULL);
    if (a == 0 && term) term();
    log_msg("browser", "opened %s (user=0x%08x launch=0x%08x)", url, (unsigned)a, (unsigned)b);
    return b;
}

static void handle_post_open_browser(int fd, const char *body) {
    char url[MAX_URL_LEN] = "";
    if (json_get_string(body, "url", url, sizeof(url)) != 0 ||
        (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        send_json(fd, 400, "{\"error\":\"URL invalida para abrir no navegador.\"}");
        return;
    }
    int rc = ps5_open_browser(url);
    if (rc != 0) {
        send_json(fd, 500, "{\"error\":\"Nao foi possivel abrir o navegador do PS5.\"}");
        return;
    }
    send_json(fd, 200, "{\"ok\":true}");
}

static void handle_post_settings(int fd, const char *body) {
    pthread_mutex_lock(&g_mutex);
    char dir[MAX_PATH_LEN];
    if (json_get_string(body, "default_dir", dir, sizeof(dir)) == 0 && dir[0]) {
        strncpy(g_settings.default_dir, dir, sizeof(g_settings.default_dir) - 1);
    }
    int ci = json_get_int(body, "default_conns_internal", g_settings.default_conns_internal);
    int cu = json_get_int(body, "default_conns_usb", g_settings.default_conns_usb);
    g_settings.default_conns_internal = (ci < 1) ? 1 : (ci > MAX_CONNS ? MAX_CONNS : ci);
    g_settings.default_conns_usb = (cu < 1) ? 1 : (cu > MAX_CONNS ? MAX_CONNS : cu);
    g_settings.default_insecure = json_get_bool(body, "default_insecure", g_settings.default_insecure);
    g_settings.auto_resume_on_start = json_get_bool(body, "auto_resume_on_start", g_settings.auto_resume_on_start);
    g_settings.notify_toast = json_get_bool(body, "notify_toast", g_settings.notify_toast);
    settings_save_locked();
    pthread_mutex_unlock(&g_mutex);
    send_json(fd, 200, "{\"ok\":true}");
}

static void *handle_client(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char *req = (char *)malloc(32768);
    if (!req) {
        close(fd);
        return NULL;
    }
    ssize_t total = 0;
    char *hdr_end = NULL;
    while (total < 32767) {
        ssize_t n = recv(fd, req + total, (size_t)(32767 - total), 0);
        if (n <= 0) break;
        total += n;
        req[total] = '\0';
        hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) {
        free(req);
        close(fd);
        return NULL;
    }

    size_t content_length = 0;
    char *cl = strcasestr(req, "\r\nContent-Length:");
    if (cl) {
        content_length = (size_t)strtoul(cl + 17, NULL, 10);
    }
    char *body = hdr_end + 4;
    size_t body_got = (size_t)(total - (body - req));
    while (body_got < content_length && total < 32767) {
        ssize_t n = recv(fd, req + total, (size_t)(32767 - total), 0);
        if (n <= 0) break;
        total += n;
        body_got += (size_t)n;
        req[total] = '\0';
    }

    char method[16] = "", target[1024] = "";
    sscanf(req, "%15s %1023s", method, target);

    char *query = strchr(target, '?');
    if (query) {
        *query = '\0';
        query++;
    }

    if (strcmp(method, "OPTIONS") == 0) {
        send_http_response(fd, 200, "OK", "text/plain", "", 0);
    } else if (strcmp(method, "GET") == 0 && (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0)) {
        send_http_response(fd, 200, "OK", "text/html; charset=utf-8",
                           (const char *)WEB_UI_HTML, strlen(WEB_UI_HTML));
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/status") == 0) {
        handle_get_status(fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/logs") == 0) {
        handle_get_logs(fd);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/files") == 0) {
        handle_get_files(fd, query);
    } else if (strcmp(method, "GET") == 0 && strcmp(target, "/api/debrid") == 0) {
        handle_get_debrid(fd);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/debrid") == 0) {
        handle_post_debrid(fd, body);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/debrid/download") == 0) {
        handle_post_debrid_download(fd, body);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/downloads") == 0) {
        handle_post_download(fd, body);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/open-browser") == 0) {
        handle_post_open_browser(fd, body);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/settings") == 0) {
        handle_post_settings(fd, body);
    } else if (strcmp(method, "POST") == 0 && strcmp(target, "/api/shutdown") == 0) {
        send_json(fd, 200, "{\"ok\":true}");
        g_running = 0;
    } else if (strncmp(target, "/api/downloads/", 15) == 0) {
        int id = atoi(target + 15);
        const char *sub = strchr(target + 15, '/');
        if (strcmp(method, "POST") == 0 && sub && strcmp(sub, "/pause") == 0) {
            engine_pause_download(id);
            send_json(fd, 200, "{\"ok\":true}");
        } else if (strcmp(method, "POST") == 0 && sub && strcmp(sub, "/resume") == 0) {
            engine_resume_download(id);
            send_json(fd, 200, "{\"ok\":true}");
        } else if (strcmp(method, "POST") == 0 && sub && strcmp(sub, "/retry") == 0) {
            engine_retry_download(id);
            send_json(fd, 200, "{\"ok\":true}");
        } else if (strcmp(method, "POST") == 0 && sub && strcmp(sub, "/url") == 0) {
            char new_url[MAX_URL_LEN] = "";
            if (json_get_string(body, "url", new_url, sizeof(new_url)) != 0 || engine_replace_url(id, new_url) != 0) {
                send_json(fd, 400, "{\"error\":\"Informe uma URL valida (http:// ou https://).\"}");
            } else {
                send_json(fd, 200, "{\"ok\":true}");
            }
        } else if (strcmp(method, "DELETE") == 0 && !sub) {
            bool rm = (query && strstr(query, "delete_file=1") != NULL) ||
                      (query && strstr(query, "delete_file=true") != NULL);
            engine_delete_download(id, rm);
            send_json(fd, 200, "{\"ok\":true}");
        } else {
            send_json(fd, 404, "{\"error\":\"Endpoint nao encontrado\"}");
        }
    } else {
        send_json(fd, 404, "{\"error\":\"Nao encontrado\"}");
    }

    free(req);
    close(fd);
    return NULL;
}

void *http_server_thread(void *arg) {
    (void)arg;
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        log_msg("server", "socket() failed: %d", errno);
        return NULL;
    }
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
    setsockopt(srv, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(FLOWDL_PORT);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_msg("server", "bind(:%d) failed: %d", FLOWDL_PORT, errno);
        close(srv);
        return NULL;
    }
    if (listen(srv, 16) < 0) {
        log_msg("server", "listen() failed: %d", errno);
        close(srv);
        return NULL;
    }
    log_msg("server", "Web UI listening on http://%s:%d", g_local_ip, FLOWDL_PORT);

    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv, &rfds);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        int r = select(srv + 1, &rfds, NULL, NULL, &tv);
        if (r <= 0) continue;

        struct sockaddr_in cli;
        socklen_t clilen = sizeof(cli);
        int cfd = accept(srv, (struct sockaddr *)&cli, &clilen);
        if (cfd < 0) continue;

        /* Handle inline on server thread: zero pthread stack/race risk on PS5 */
        handle_client((void *)(intptr_t)cfd);
    }

    close(srv);
    log_msg("server", "Web UI stopped");
    return NULL;
}
