#include "common.h"

#include <ctype.h>
#include <dlfcn.h>
#include <ps5/kernel.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

/* Automatic browser link-catcher inspired by jpemendonca/PS5-Download-Manager (src/catch.c).
 * When a link returns an HTML page (like vik1ngf1le.online/f/...), FlowDL opens the PS5 browser
 * to that page, reads ONLY newly appearing URLs from SceNKNetworkProc via kernel_proc_copyout,
 * probes candidates safely with libSceHttp2, and automatically starts downloading the real file. */

#define CATCH_WATCH_MS     120000
#define CATCH_CHUNK        65536
#define CATCH_CHUNK_MS     8
#define CATCH_SLICE        (4 * 1024 * 1024)
#define CATCH_OVERLAP      (MAX_URL_LEN * 2)
#define CATCH_MAX_PROC     4
#define CATCH_MAX_SEEN     256
#define CATCH_MAX_OLD      2048
#define CATCH_MAX_TRIES    64
#define CATCH_MAX_GUESSES  8
#define CATCH_MIN_FILE     (1024 * 1024)

typedef struct {
    int      pid;
    uint64_t at;
} CatchProc;

static pthread_mutex_t g_catch_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int    g_catch_active = 0;
static volatile int    g_catch_cancel = 0;
static int             g_catch_dl_id = -1;
static char            g_catch_page[MAX_URL_LEN] = "";
static char            g_catch_status[128] = "idle";
static uint64_t        g_old_hashes[CATCH_MAX_OLD];
static int             g_old_count = 0;
static uint64_t        g_seen_hashes[CATCH_MAX_SEEN];
static int             g_seen_count = 0;
static int             g_reading_old = 0;
static int             g_tries = 0;
static int             g_guesses = 0;
static char            g_cand_urls[64][MAX_URL_LEN];
static int             g_cand_count = 0;

static uint64_t fnv1a_64(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static bool hash_in_list(const uint64_t *arr, int count, uint64_t h) {
    for (int i = 0; i < count; i++) {
        if (arr[i] == h) return true;
    }
    return false;
}

static bool is_static_junk(const char *url) {
    const char *q = strchr(url, '?');
    size_t len = q ? (size_t)(q - url) : strlen(url);
    static const char *const exts[] = {
        ".js", ".css", ".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg",
        ".ico", ".woff", ".woff2", ".ttf", ".otf", ".map", ".json", ".xml",
        ".mp4", ".webm", ".m3u8", ".elf", NULL
    };
    for (int i = 0; exts[i]; i++) {
        size_t el = strlen(exts[i]);
        if (len >= el && strncasecmp(url + len - el, exts[i], el) == 0) {
            return true;
        }
    }
    if (strcasestr(url, "google-analytics") || strcasestr(url, "googletagmanager") ||
        strcasestr(url, "doubleclick") || strcasestr(url, "cloudflareinsights") ||
        strcasestr(url, "fonts.googleapis") || strcasestr(url, "fonts.gstatic") ||
        strcasestr(url, "ps5-payloads-mirror") || strcasestr(url, "raw.githubusercontent.com") ||
        strcasestr(url, "127.0.0.1:8135") || strcasestr(url, "192.168.")) {
        return true;
    }
    return false;
}

static void note_url(const char *link) {
    if (!link || !link[0]) return;
    if (strncmp(link, "https://", 8) != 0 && strncmp(link, "http://", 7) != 0) return;
    uint64_t h = fnv1a_64(link);
    if (g_reading_old) {
        if (g_old_count < CATCH_MAX_OLD && !hash_in_list(g_old_hashes, g_old_count, h)) {
            g_old_hashes[g_old_count++] = h;
        }
        return;
    }
    if (hash_in_list(g_old_hashes, g_old_count, h)) return;
    if (hash_in_list(g_seen_hashes, g_seen_count, h)) return;
    if (is_static_junk(link)) return;
    if (strcmp(link, g_catch_page) == 0) return;

    if (g_seen_count < CATCH_MAX_SEEN) {
        g_seen_hashes[g_seen_count++] = h;
    }
    if (g_cand_count < 64) {
        strncpy(g_cand_urls[g_cand_count], link, MAX_URL_LEN - 1);
        g_cand_urls[g_cand_count][MAX_URL_LEN - 1] = '\0';
        g_cand_count++;
    }
}

static int is_edge(unsigned c) {
    return c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '"' || c == '\'' || c == '<' || c == '>';
}

static int next_ch(const unsigned char *b, size_t len, size_t step, size_t *at, unsigned *c) {
    if (*at + step > len || (step == 2 && b[*at + 1])) return 0;
    *c = b[*at];
    *at += step;
    if (*c == '\\' && *at + step <= len && b[*at] == '/' && (step == 1 || !b[*at + 1])) {
        *c = '/';
        *at += step;
    }
    return 1;
}

static void scan_links_in_buf(const unsigned char *b, size_t len) {
    static const char http[] = "http";
    for (size_t step = 1; step <= 2; step++) {
        for (size_t i = 0; i + 12 * step <= len; i++) {
            if (b[i] != 'h') continue;
            size_t k = 0;
            while (k < 4 && b[i + k * step] == (unsigned char)http[k] &&
                   (step == 1 || !b[i + k * step + 1])) k++;
            if (k < 4 || (i >= step && !is_edge(b[i - step]))) continue;

            char link[MAX_URL_LEN];
            size_t at = i, o = 0;
            unsigned c = 0;
            int whole = 0;
            while (o + 1 < sizeof(link) && next_ch(b, len, step, &at, &c)) {
                if (is_edge(c)) { whole = 1; break; }
                if (c < 33 || c > 126 || c == '\\' || c == '^' || c == '`' ||
                    c == '{' || c == '}' || c == '|') break;
                link[o++] = (char)c;
                if (o >= 5 && memcmp(link + o - 5, "&amp;", 5) == 0) o -= 4;
            }
            link[o] = '\0';
            if (!whole) continue;
            size_t head = (strncmp(link, "https://", 8) == 0) ? 8 :
                          (strncmp(link, "http://", 7) == 0) ? 7 : 0;
            if (head && o > head + 3) note_url(link);
        }
    }
}

static void *sysctl_query(int what, int pid, size_t *out_sz) {
    int mib[4] = { CTL_KERN, KERN_PROC, what, pid };
    *out_sz = 0;
    if (sysctl(mib, 4, NULL, out_sz, NULL, 0) != 0 || *out_sz == 0 || *out_sz > 8 * 1024 * 1024) {
        return NULL;
    }
    size_t cap = *out_sz + 65536;
    void *buf = calloc(1, cap);
    if (!buf) return NULL;
    *out_sz = cap;
    if (sysctl(mib, 4, buf, out_sz, NULL, 0) == 0 && *out_sz <= cap) return buf;
    free(buf);
    return NULL;
}

static int find_browser_procs(CatchProc *list, int max) {
    size_t sz = 0;
    int n = 0, len = 0;
    unsigned char *buf = (unsigned char *)sysctl_query(KERN_PROC_PROC, 0, &sz);
    for (size_t o = 0; buf && o + sizeof(int) <= sz && n < max; o += (size_t)len) {
        struct kinfo_proc k;
        memcpy(&len, buf + o, sizeof(len));
        if (len <= 0 || (size_t)len > sz - o) break;
        memset(&k, 0, sizeof(k));
        memcpy(&k, buf + o, (size_t)len < sizeof(k) ? (size_t)len : sizeof(k));
        if (k.ki_pid <= 0 || strncmp(k.ki_comm, "SceNKNetworkProc", 16) != 0) continue;
        list[n].pid = k.ki_pid;
        list[n].at = 0;
        n++;
    }
    free(buf);
    return n;
}

static void read_proc_slice(CatchProc *p) {
    size_t sz = 0, done = 0, kept = 0;
    int len = 0, ended = 1;
    unsigned char *map = (unsigned char *)sysctl_query(KERN_PROC_VMMAP, p->pid, &sz);
    unsigned char *buf = (unsigned char *)malloc(CATCH_OVERLAP + CATCH_CHUNK);
    for (size_t o = 0; map && buf && o + sizeof(int) <= sz; o += (size_t)len) {
        struct kinfo_vmentry e;
        memcpy(&len, map + o, sizeof(len));
        if (len <= 0 || (size_t)len > sz - o) break;
        memset(&e, 0, sizeof(e));
        memcpy(&e, map + o, (size_t)len < sizeof(e) ? (size_t)len : sizeof(e));
        int is_data = (e.kve_type == KVME_TYPE_DEFAULT || e.kve_type == KVME_TYPE_SWAP) &&
                      !e.kve_path[0] &&
                      (e.kve_protection & (KVME_PROT_READ | KVME_PROT_WRITE)) == (KVME_PROT_READ | KVME_PROT_WRITE) &&
                      !(e.kve_protection & KVME_PROT_EXEC) &&
                      !(e.kve_flags & KVME_FLAG_NOCOREDUMP) &&
                      e.kve_start >= 0x4000 && e.kve_end <= INT64_MAX;
        if (!is_data || e.kve_end <= p->at) continue;
        uint64_t at = (p->at > e.kve_start) ? p->at : e.kve_start;
        kept = 0;
        while (at < e.kve_end && done < CATCH_SLICE && !g_catch_cancel) {
            size_t take = (e.kve_end - at < CATCH_CHUNK) ? (size_t)(e.kve_end - at) : CATCH_CHUNK;
            if (!g_reading_old) usleep(CATCH_CHUNK_MS * 1000);
            if (kernel_proc_copyout(p->pid, (intptr_t)at, buf + kept, take) != 0) {
                kept = 0;
            } else {
                scan_links_in_buf(buf, kept + take);
                size_t all = kept + take;
                kept = (all < CATCH_OVERLAP) ? all : CATCH_OVERLAP;
                memmove(buf, buf + all - kept, kept);
            }
            at += take;
            done += take;
        }
        if (at < e.kve_end) {
            p->at = (at - e.kve_start > CATCH_OVERLAP) ? (at - CATCH_OVERLAP) : e.kve_start;
            ended = 0;
            break;
        }
        p->at = e.kve_end;
    }
    if (ended) p->at = 0;
    free(buf);
    free(map);
}

int ps5_open_browser_url(const char *url) {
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
        log_msg("catch", "sceSystemServiceLaunchWebBrowser not found");
        return -1;
    }
    int a = init ? init(NULL) : -1;
    int b = launch(url, NULL);
    if (a == 0 && term) term();
    log_msg("catch", "browser opened %s (user=0x%08x launch=0x%08x)", url, (unsigned)a, (unsigned)b);
    return b;
}

static int score_candidate(const char *url) {
    if (strcasestr(url, ".pkg") || strcasestr(url, ".zip") ||
        strcasestr(url, ".rar") || strcasestr(url, ".7z") ||
        strcasestr(url, ".iso") || strcasestr(url, "s3.") ||
        strcasestr(url, "vikingfile.com/d/") ||
        strcasestr(url, "response-content-disposition") ||
        strcasestr(url, "X-Amz-Signature")) {
        return 10;
    }
    return 1;
}

static void *catch_worker(void *arg) {
    (void)arg;
    CatchProc procs[CATCH_MAX_PROC];
    int nproc = 0;

    g_old_count = 0;
    g_seen_count = 0;
    g_cand_count = 0;
    g_tries = 0;
    g_guesses = 0;

    /* Open browser FIRST if SceNKNetworkProc is not running yet, then snapshot old URLs cleanly */
    ps5_notify("FlowDL: clique em Download", "Abrindo navegador para capturar o link direto...");
    ps5_open_browser_url(g_catch_page);

    uint64_t t_wait = now_mono_ms();
    while (nproc == 0 && (now_mono_ms() - t_wait) < 8000 && !g_catch_cancel) {
        usleep(400 * 1000);
        nproc = find_browser_procs(procs, CATCH_MAX_PROC);
    }
    /* Give the browser 1s to load existing state before snapshotting old URLs */
    usleep(1000 * 1000);
    g_reading_old = 1;
    uint64_t t_old = now_mono_ms();
    for (int i = 0; i < nproc && (now_mono_ms() - t_old) < 10000 && !g_catch_cancel; i++) {
        read_proc_slice(&procs[i]);
    }
    g_reading_old = 0;
    log_msg("catch", "snapshot %d old link(s) from %d browser proc(s) for dl #%d -> %s",
            g_old_count, nproc, g_catch_dl_id, g_catch_page);

    pthread_mutex_lock(&g_catch_mtx);
    strncpy(g_catch_status, "watching", sizeof(g_catch_status) - 1);
    pthread_mutex_unlock(&g_catch_mtx);

    uint64_t start_ms = now_mono_ms();
    bool found = false;

    while (!g_catch_cancel && g_running && (now_mono_ms() - start_ms) < CATCH_WATCH_MS && !found) {
        usleep(700 * 1000);
        if (nproc == 0) {
            nproc = find_browser_procs(procs, CATCH_MAX_PROC);
        }
        g_cand_count = 0;
        for (int i = 0; i < nproc && !g_catch_cancel; i++) {
            read_proc_slice(&procs[i]);
        }

        /* Probe high-scoring candidates first */
        for (int pass = 0; pass < 2 && !found && !g_catch_cancel; pass++) {
            for (int c = 0; c < g_cand_count && g_tries < CATCH_MAX_TRIES && !found && !g_catch_cancel; c++) {
                int sc = score_candidate(g_cand_urls[c]);
                if ((pass == 0 && sc < 10) || (pass == 1 && sc >= 10)) continue;
                if (sc < 10 && g_guesses >= CATCH_MAX_GUESSES) continue;
                if (sc < 10) g_guesses++;
                g_tries++;
                int64_t fsz = -1;
                int st = 0;
                if (sc >= 10) {
                    log_msg("catch", "probing high-score candidate: %s", g_cand_urls[c]);
                }
                if (engine_probe_is_file(g_cand_urls[c], &st, &fsz) && fsz >= CATCH_MIN_FILE) {
                    log_msg("catch", "FOUND direct file (%lld bytes, HTTP %d): %s",
                            (long long)fsz, st, g_cand_urls[c]);
                    /* Mark inactive BEFORE queuing download so kernel_proc_copyout never races download */
                    pthread_mutex_lock(&g_catch_mtx);
                    strncpy(g_catch_status, "added", sizeof(g_catch_status) - 1);
                    g_catch_active = 0;
                    pthread_mutex_unlock(&g_catch_mtx);
                    engine_replace_url(g_catch_dl_id, g_cand_urls[c]);
                    ps5_notify("FlowDL: link capturado!", "Iniciando download automatico...");
                    char panel[128];
                    snprintf(panel, sizeof(panel), "http://127.0.0.1:%d/", FLOWDL_PORT);
                    ps5_open_browser_url(panel);
                    found = true;
                    break;
                }
            }
        }
    }

    pthread_mutex_lock(&g_catch_mtx);
    strncpy(g_catch_status, found ? "added" : (g_catch_cancel ? "cancelled" : "timeout"),
            sizeof(g_catch_status) - 1);
    g_catch_active = 0;
    pthread_mutex_unlock(&g_catch_mtx);
    log_msg("catch", "finished (found=%d, tries=%d)", found ? 1 : 0, g_tries);
    return NULL;
}

int catch_start(int dl_id, const char *page_url) {
    pthread_mutex_lock(&g_catch_mtx);
    if (g_catch_active) {
        pthread_mutex_unlock(&g_catch_mtx);
        return 0; /* already watching */
    }
    g_catch_active = 1;
    g_catch_cancel = 0;
    g_catch_dl_id = dl_id;
    strncpy(g_catch_page, page_url, sizeof(g_catch_page) - 1);
    g_catch_page[sizeof(g_catch_page) - 1] = '\0';
    strncpy(g_catch_status, "opening", sizeof(g_catch_status) - 1);
    pthread_mutex_unlock(&g_catch_mtx);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, catch_worker, NULL) != 0) {
        pthread_mutex_lock(&g_catch_mtx);
        g_catch_active = 0;
        strncpy(g_catch_status, "failed", sizeof(g_catch_status) - 1);
        pthread_mutex_unlock(&g_catch_mtx);
        pthread_attr_destroy(&attr);
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

void catch_cancel(void) {
    g_catch_cancel = 1;
}

bool catch_is_active(void) {
    return g_catch_active != 0;
}

const char *catch_status_str(void) {
    return g_catch_status;
}
