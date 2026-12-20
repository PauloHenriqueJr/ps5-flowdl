#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

DebridConfig g_debrid;

static void url_encode(char *dst, size_t dst_sz, const char *src) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    while (*src && j + 4 < dst_sz) {
        unsigned char c = (unsigned char)*src++;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[j++] = (char)c;
        } else {
            dst[j++] = '%';
            dst[j++] = hex[(c >> 4) & 0xF];
            dst[j++] = hex[c & 0xF];
        }
    }
    dst[j] = '\0';
}

void debrid_load(void) {
    memset(&g_debrid, 0, sizeof(g_debrid));
    strcpy(g_debrid.active_provider, "realdebrid");

    size_t len = 0;
    char *raw = read_file_alloc(FLOWDL_DEBRID_FILE, &len);
    if (!raw) return;

    json_get_string(raw, "torbox_key", g_debrid.torbox_key, sizeof(g_debrid.torbox_key));
    json_get_string(raw, "realdebrid_key", g_debrid.realdebrid_key, sizeof(g_debrid.realdebrid_key));
    json_get_string(raw, "alldebrid_key", g_debrid.alldebrid_key, sizeof(g_debrid.alldebrid_key));
    json_get_string(raw, "premiumize_key", g_debrid.premiumize_key, sizeof(g_debrid.premiumize_key));
    json_get_string(raw, "active_provider", g_debrid.active_provider, sizeof(g_debrid.active_provider));
    free(raw);
}

void debrid_save(void) {
    char tb[512], rd[512], ad[512], pm[512], ap[64];
    json_escape(tb, sizeof(tb), g_debrid.torbox_key);
    json_escape(rd, sizeof(rd), g_debrid.realdebrid_key);
    json_escape(ad, sizeof(ad), g_debrid.alldebrid_key);
    json_escape(pm, sizeof(pm), g_debrid.premiumize_key);
    json_escape(ap, sizeof(ap), g_debrid.active_provider);

    char buf[2560];
    int n = snprintf(buf, sizeof(buf),
        "{\n"
        "  \"torbox_key\": \"%s\",\n"
        "  \"realdebrid_key\": \"%s\",\n"
        "  \"alldebrid_key\": \"%s\",\n"
        "  \"premiumize_key\": \"%s\",\n"
        "  \"active_provider\": \"%s\"\n"
        "}\n",
        tb, rd, ad, pm, ap);
    if (n > 0) write_file_atomic(FLOWDL_DEBRID_FILE, buf, (size_t)n);
}

static void format_debrid_error(const char *provider_label, const char *raw_err, int status,
                                char *out_err, size_t out_err_sz) {
    if (status == 0) {
        snprintf(out_err, out_err_sz,
                 "Sem resposta de rede/SSL ao contatar %s. Verifique a internet ou desmarque 'Usar Debrid'.",
                 provider_label);
        return;
    }
    if (raw_err && (strcasestr(raw_err, "too big") || strcasestr(raw_err, "file size") ||
                    strcasestr(raw_err, "size limit") || strcasestr(raw_err, "DOWNLOAD_SIZE"))) {
        snprintf(out_err, out_err_sz,
                 "O %s nao aceita arquivos desse tamanho (limite do servidor/plano). "
                 "Desmarque 'Usar Debrid' para baixar direto ou tente outro provedor.",
                 provider_label);
        return;
    }
    if (status == 401 || status == 403 ||
        (raw_err && (strcasestr(raw_err, "bad token") || strcasestr(raw_err, "invalid api") ||
                     strcasestr(raw_err, "unauthorized") || strcasestr(raw_err, "AUTH")))) {
        snprintf(out_err, out_err_sz,
                 "API key do %s invalida ou expirada. Atualize a chave na aba Debrid.",
                 provider_label);
        return;
    }
    if (raw_err && (strcasestr(raw_err, "unsupported") || strcasestr(raw_err, "hoster_unsupported") ||
                    strcasestr(raw_err, "not supported"))) {
        snprintf(out_err, out_err_sz,
                 "O %s nao suporta este site/hoster. Desmarque 'Usar Debrid' para baixar direto.",
                 provider_label);
        return;
    }
    if (status == 429 || (raw_err && strcasestr(raw_err, "limit"))) {
        snprintf(out_err, out_err_sz,
                 "Limite de requisicoes ou cota atingida no %s. Tente novamente mais tarde.",
                 provider_label);
        return;
    }
    if (raw_err && raw_err[0]) {
        snprintf(out_err, out_err_sz, "%s: %s", provider_label, raw_err);
        return;
    }
    snprintf(out_err, out_err_sz, "%s respondeu HTTP %d.", provider_label, status);
}

int debrid_unrestrict(const char *provider, const char *link,
                      char *out_url, size_t out_url_sz,
                      char *out_name, size_t out_name_sz,
                      char *out_err, size_t out_err_sz) {
    out_url[0] = out_name[0] = out_err[0] = '\0';
    if (!provider || !provider[0]) provider = g_debrid.active_provider;
    if (!link || !link[0]) {
        snprintf(out_err, out_err_sz, "Informe um link para converter via Debrid.");
        return -1;
    }

    char *resp = (char *)malloc(32768);
    if (!resp) {
        snprintf(out_err, out_err_sz, "Memoria insuficiente.");
        return -1;
    }
    char *enc = (char *)malloc(4096);
    char *body = (char *)malloc(4608);
    if (!enc || !body) {
        free(resp); free(enc); free(body);
        snprintf(out_err, out_err_sz, "Memoria insuficiente.");
        return -1;
    }
    url_encode(enc, 4096, link);

    int status = 0;
    int rc = -1;

    if (strcmp(provider, "realdebrid") == 0) {
        if (!g_debrid.realdebrid_key[0]) {
            snprintf(out_err, out_err_sz, "Configure a API key do Real-Debrid na aba Debrid.");
            goto done;
        }
        snprintf(body, 4608, "link=%s", enc);
        rc = engine_http_post_form("https://api.real-debrid.com/rest/1.0/unrestrict/link",
                                   g_debrid.realdebrid_key,
                                   "application/x-www-form-urlencoded",
                                   body, resp, 32768, &status);
        if (rc == 0 && status == 200) {
            if (json_get_string(resp, "download", out_url, out_url_sz) == 0 && out_url[0]) {
                json_get_string(resp, "filename", out_name, out_name_sz);
                rc = 0;
                goto done;
            }
        }
        char raw_err[256] = "";
        json_get_string(resp, "error", raw_err, sizeof(raw_err));
        format_debrid_error("Real-Debrid", raw_err, status, out_err, out_err_sz);
        rc = -1;
    } else if (strcmp(provider, "alldebrid") == 0) {
        if (!g_debrid.alldebrid_key[0]) {
            snprintf(out_err, out_err_sz, "Configure a API key do AllDebrid na aba Debrid.");
            goto done;
        }
        snprintf(body, 4608,
                 "https://api.alldebrid.com/v4/link/unlock?agent=FlowDL&apikey=%s&link=%s",
                 g_debrid.alldebrid_key, enc);
        rc = engine_http_get_text(body, NULL, resp, 32768, &status);
        if (rc == 0 && status == 200) {
            if (json_get_string(resp, "link", out_url, out_url_sz) == 0 && out_url[0]) {
                json_get_string(resp, "filename", out_name, out_name_sz);
                rc = 0;
                goto done;
            }
        }
        char raw_err[256] = "";
        json_get_string(resp, "message", raw_err, sizeof(raw_err));
        format_debrid_error("AllDebrid", raw_err, status, out_err, out_err_sz);
        rc = -1;
    } else if (strcmp(provider, "premiumize") == 0) {
        if (!g_debrid.premiumize_key[0]) {
            snprintf(out_err, out_err_sz, "Configure a API key do Premiumize na aba Debrid.");
            goto done;
        }
        snprintf(body, 4608, "apikey=%s&src=%s", g_debrid.premiumize_key, enc);
        rc = engine_http_post_form("https://www.premiumize.me/api/transfer/directdl",
                                   NULL,
                                   "application/x-www-form-urlencoded",
                                   body, resp, 32768, &status);
        if (rc == 0 && status == 200) {
            if (json_get_string(resp, "location", out_url, out_url_sz) == 0 && out_url[0]) {
                json_get_string(resp, "filename", out_name, out_name_sz);
                rc = 0;
                goto done;
            }
        }
        char raw_err[256] = "";
        json_get_string(resp, "message", raw_err, sizeof(raw_err));
        format_debrid_error("Premiumize", raw_err, status, out_err, out_err_sz);
        rc = -1;
    } else if (strcmp(provider, "torbox") == 0) {
        if (!g_debrid.torbox_key[0]) {
            snprintf(out_err, out_err_sz, "Configure a API key do TorBox na aba Debrid.");
            goto done;
        }
        /* Create web download job */
        snprintf(body, 4608, "link=%s", enc);
        rc = engine_http_post_form("https://api.torbox.app/v1/api/webdl/createwebdownload",
                                   g_debrid.torbox_key,
                                   "application/x-www-form-urlencoded",
                                   body, resp, 32768, &status);
        if (rc == 0 && status == 200) {
            int web_id = json_get_int(resp, "webdownload_id", -1);
            if (web_id < 0) web_id = json_get_int(resp, "id", -1);
            if (web_id >= 0) {
                snprintf(body, 4608,
                         "https://api.torbox.app/v1/api/webdl/requestdl?token=%s&web_id=%d&file_id=0",
                         g_debrid.torbox_key, web_id);
                if (engine_http_get_text(body, NULL, resp, 32768, &status) == 0 && status == 200) {
                    if (json_get_string(resp, "data", out_url, out_url_sz) == 0 &&
                        strncmp(out_url, "http", 4) == 0) {
                        extract_filename_from_url(out_url, out_name, out_name_sz);
                        rc = 0;
                        goto done;
                    }
                }
            }
        }
        char raw_err[256] = "";
        if (json_get_string(resp, "detail", raw_err, sizeof(raw_err)) != 0 || !raw_err[0]) {
            json_get_string(resp, "error", raw_err, sizeof(raw_err));
        }
        format_debrid_error("TorBox", raw_err, status, out_err, out_err_sz);
        rc = -1;
    } else {
        snprintf(out_err, out_err_sz, "Provedor Debrid desconhecido: %s", provider);
        rc = -1;
    }

done:
    log_msg("debrid", "provider=%s status=%d rc=%d err=%s", provider, status, rc, out_err);
    free(resp);
    free(enc);
    free(body);
    return rc;
}
