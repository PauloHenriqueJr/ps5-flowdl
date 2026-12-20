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

/* Automatic browser link-catcher aligned with jpemendonca/PS5-Download-Manager (src/catch.c).
 * - Snapshots ALL memory slices of SceNKNetworkProc into g_old_hashes before watching.
 * - Filters strictly by site/extension/query disposition and blocks unrelated GitHub/Payload Manager URLs.
 * - Stops kernel_proc_copyout completely before queuing the captured direct download. */

#define CATCH_WATCH_MS     120000
#define CATCH_OLD_MS       15000
#define CATCH_CHUNK        65536
#define CATCH_CHUNK_MS     8
#define CATCH_SLICE        (4 * 1024 * 1024)
#define CATCH_OVERLAP      (MAX_URL_LEN * 2)
#define CATCH_MAX_PROC     4
#define CATCH_MAX_SEEN     256
#define CATCH_MAX_OLD      4096
#define CATCH_MAX_TAKEN    64
#define CATCH_MAX_TRIES    48
#define CATCH_MAX_GUESSES  10
#define CATCH_RETRY_MS     10000
#define CATCH_MIN_FILE     (1024 * 1024)

typedef struct {
    int      pid;
    int64_t  started;
    uint64_t at;
} CatchProc;

typedef struct {
    uint64_t hash;
    int      tries;
    uint64_t again_ms; /* 0 = retry never */
} SeenEntry;

typedef struct {
    char url[MAX_URL_LEN];
    int  score;
} CandEntry;

static pthread_mutex_t g_catch_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int    g_catch_active = 0;
static volatile int    g_catch_cancel = 0;
static int             g_catch_dl_id = -1;
static char            g_catch_page[MAX_URL_LEN] = "";
static char            g_catch_status[128] = "idle";

static uint64_t        g_old_hashes[CATCH_MAX_OLD];
static int             g_old_count = 0;
static SeenEntry       g_seen[CATCH_MAX_SEEN];
static int             g_seen_count = 0;
static CandEntry       g_cands[CATCH_MAX_SEEN];
static int             g_cand_count = 0;
static struct {
    uint64_t link;
    uint64_t page;
} g_taken[CATCH_MAX_TAKEN];
static int             g_taken_count = 0;

static int             g_reading_old = 0;
static int             g_tries = 0;
static int             g_guesses = 0;
static size_t          g_scan_bytes = 0;
static int             g_scan_slices = 0;

static uint64_t fnv1a_64(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t page_hash(const char *page) {
    char tmp[MAX_URL_LEN];
    snprintf(tmp, sizeof(tmp), "%.*s", (int)strcspn(page, "#"), page);
    return fnv1a_64(tmp);
}

static bool old_has_hash(uint64_t h) {
    for (int i = 0; i < g_old_count; i++) {
        if (g_old_hashes[i] == h) return true;
    }
    return false;
}

static bool taken_before(const char *page, const char *link) {
    uint64_t lh = fnv1a_64(link);
    uint64_t ph = page_hash(page);
    int n = (g_taken_count < CATCH_MAX_TAKEN) ? g_taken_count : CATCH_MAX_TAKEN;
    for (int i = 0; i < n; i++) {
        if (g_taken[i].link == lh && g_taken[i].page == ph) return true;
    }
    return false;
}

static void mark_taken(const char *page, const char *link) {
    int i = g_taken_count++ % CATCH_MAX_TAKEN;
    g_taken[i].link = fnv1a_64(link);
    g_taken[i].page = page_hash(page);
}

static bool split_url(const char *url, char *host, size_t n, const char **path) {
    const char *s = !strncasecmp(url, "https://", 8) ? url + 8 :
                    !strncasecmp(url, "http://", 7) ? url + 7 : NULL;
    if (!s) return false;
    size_t all = strcspn(s, "/?#");
    size_t len = strcspn(s, ":/?#");
    if (len == 0 || len >= n || memchr(s, '@', all)) return false;
    for (size_t i = 0; i < len; i++) host[i] = (char)tolower((unsigned char)s[i]);
    host[len] = '\0';
    *path = s + all;
    return true;
}

static const char *site_of(const char *host) {
    const char *dot[3] = { NULL, NULL, NULL };
    for (const char *p = host; *p; p++) {
        if (*p == '.') {
            dot[2] = dot[1];
            dot[1] = dot[0];
            dot[0] = p;
        }
    }
    if (!dot[1]) return host;
    size_t last = strlen(dot[0] + 1);
    size_t second = (size_t)(dot[0] - dot[1] - 1);
    if (last == 2 && second <= 3) return dot[2] ? dot[2] + 1 : host;
    return dot[1] + 1;
}

static bool same_site(const char *a, const char *b) {
    const char *x = site_of(a);
    const char *y = site_of(b);
    if (strcmp(x, y) == 0) return true;
    /* Vikingfile redirects its file pages to vik1ngf1le.online */
    if ((strcmp(x, "vikingfile.com") == 0 && strcmp(y, "vik1ngf1le.online") == 0) ||
        (strcmp(x, "vik1ngf1le.online") == 0 && strcmp(y, "vikingfile.com") == 0)) {
        return true;
    }
    return false;
}

static bool private_host(const char *h) {
    int a = 0, b = 0;
    size_t hl = strlen(h);
    if (!strchr(h, '.') || (hl > 6 && strcmp(h + hl - 6, ".local") == 0)) return true;
    if (h[strspn(h, "0123456789.")] != '\0' || sscanf(h, "%d.%d.", &a, &b) != 2) return false;
    return a == 0 || a == 10 || a == 127 || a >= 224 ||
           (a == 100 && b >= 64 && b < 128) ||
           (a == 169 && b == 254) ||
           (a == 172 && b >= 16 && b < 32) ||
           (a == 192 && b == 168);
}

static bool has_ext(const char *s, size_t len, const char *const *list) {
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '.') continue;
        for (int k = 0; list[k]; k++) {
            size_t n = strlen(list[k]);
            if (i + 1 + n <= len && strncasecmp(s + i + 1, list[k], n) == 0 &&
                (i + 1 + n == len || !isalnum((unsigned char)s[i + 1 + n]))) {
                return true;
            }
        }
    }
    return false;
}

static int score_candidate(const char *page, const char *link) {
    static const char *const files[] = {
        "zip", "rar", "7z", "pkg", "fpkg", "ffpkg", "ffpfs", "ffpfsc", "exfat",
        "tar", "tgz", "txz", "gz", "xz", "zst", "bin", "iso", "img", "r00", "001", NULL
    };
    static const char *const junk[] = {
        "html", "htm", "php", "asp", "aspx", "js", "mjs", "css", "json", "xml",
        "txt", "svg", "png", "jpg", "jpeg", "gif", "webp", "avif", "ico",
        "woff", "woff2", "ttf", "otf", "map", "wasm", "mp3", "mp4", "webm",
        "m3u8", "apk", "exe", "elf", NULL
    };
    static const char *const ways[] = {
        "/d/", "/dl/", "/download", "/get/", "/dload", NULL
    };

    char h[128], ph[128];
    const char *path = NULL, *page_path = NULL;
    if (!split_url(link, h, sizeof(h), &path) || !split_url(page, ph, sizeof(ph), &page_path)) return 0;
    if (private_host(h)) return 0;

    /* Block analytics, Payload Manager mirrors, and unrelated GitHub release archives */
    if (strcasestr(link, "google-analytics") || strcasestr(link, "googletagmanager") ||
        strcasestr(link, "doubleclick") || strcasestr(link, "cloudflareinsights") ||
        strcasestr(link, "fonts.googleapis") || strcasestr(link, "fonts.gstatic") ||
        strcasestr(link, "ps5-payloads-mirror") || strcasestr(link, "raw.githubusercontent.com")) {
        return 0;
    }
    if (!same_site(h, ph) &&
        (strcasestr(link, "github.com/") || strcasestr(link, "objects.githubusercontent.com")) &&
        (strcasestr(link, "/releases/download/") || strcasestr(link, "/archive/"))) {
        return 0;
    }

    size_t page_len = strcspn(page, "#");
    size_t link_len = strcspn(link, "#");
    if (page_len == link_len && strncmp(page, link, page_len) == 0) return 0;

    size_t len = strcspn(path, "?#");
    const char *last = path;
    const char *query = path + len;
    for (const char *p = path; p < path + len; p++) {
        if (*p == '/') last = p + 1;
    }
    size_t last_len = (size_t)(path + len - last);

    if (has_ext(last, last_len, junk)) return 0;
    if (has_ext(last, last_len, files)) return 2;
    if (*query == '?' &&
        (strcasestr(query, "filename") || strcasestr(query, "disposition") ||
         strcasestr(query, "X-Amz-Signature")) &&
        has_ext(query, strlen(query), files)) {
        return 2;
    }
    if (!same_site(h, ph) || len < 2) return 0;
    for (int i = 0; ways[i]; i++) {
        if (strncasecmp(path, ways[i], strlen(ways[i])) == 0) return 1;
    }
    /* File server subdomain of the same site with a token/code path */
    return (strcmp(h, ph) != 0 && strncmp(h, "www.", 4) != 0 && len >= 12 && !strchr(last, '.')) ? 1 : 0;
}

static void note_url(const char *link) {
    if (!link || !link[0] || strlen(link) >= MAX_URL_LEN) return;
    int sc = score_candidate(g_catch_page, link);
    if (sc <= 0) return;

    uint64_t h = fnv1a_64(link);
    if (old_has_hash(h)) return;

    if (g_reading_old) {
        if (taken_before(g_catch_page, link)) return;
        if (g_old_count < CATCH_MAX_OLD) g_old_hashes[g_old_count++] = h;
        return;
    }

    uint64_t now = now_mono_ms();
    for (int i = 0; i < g_seen_count; i++) {
        if (g_seen[i].hash == h && (g_seen[i].again_ms == 0 || now < g_seen[i].again_ms)) {
            return;
        }
    }
    for (int i = 0; i < g_cand_count; i++) {
        if (strcmp(g_cands[i].url, link) == 0) return;
    }
    if (g_cand_count < CATCH_MAX_SEEN) {
        strncpy(g_cands[g_cand_count].url, link, MAX_URL_LEN - 1);
        g_cands[g_cand_count].url[MAX_URL_LEN - 1] = '\0';
        g_cands[g_cand_count].score = sc;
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
        list[n].started = (int64_t)k.ki_start.tv_sec * 1000000LL + (int64_t)k.ki_start.tv_usec;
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
    g_scan_bytes += done;
    g_scan_slices++;
    if (buf) memset(buf, 0, CATCH_OVERLAP + CATCH_CHUNK);
    free(buf);
    free(map);
}

static void build_referer(const char *page, const char *link, char *out, size_t out_sz) {
    char a[128], b[128];
    const char *pa = NULL, *pb = NULL;
    out[0] = '\0';
    if (!split_url(page, a, sizeof(a), &pa) || !split_url(link, b, sizeof(b), &pb)) return;
    if (strcmp(a, b) == 0) {
        snprintf(out, out_sz, "%.*s", (int)strcspn(page, "#"), page);
    } else {
        snprintf(out, out_sz, "%.*s/", (int)(pa - page), page);
    }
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

static void *catch_worker(void *arg) {
    (void)arg;
    CatchProc procs[CATCH_MAX_PROC];
    CatchProc found_procs[CATCH_MAX_PROC];
    memset(procs, 0, sizeof(procs));
    int nproc = 0;

    g_old_count = 0;
    g_seen_count = 0;
    g_cand_count = 0;
    g_tries = 0;
    g_guesses = 0;
    g_scan_bytes = 0;
    g_scan_slices = 0;

    /* Snapshot ALL slices BEFORE opening the page if SceNKNetworkProc is already running
     * (prevents links from Payload Manager or earlier tabs from ever matching!) */
    nproc = find_browser_procs(procs, CATCH_MAX_PROC);
    if (nproc > 0) {
        g_reading_old = 1;
        uint64_t t_old = now_mono_ms();
        for (int i = 0; i < nproc && !g_catch_cancel; i++) {
            do {
                read_proc_slice(&procs[i]);
            } while (procs[i].at != 0 && !g_catch_cancel && (now_mono_ms() - t_old) < CATCH_OLD_MS);
        }
        g_reading_old = 0;
        log_msg("catch", "pre-open snapshot: %d old link(s) across %d slice(s) (%.1f MB) in %d proc(s) [%llu ms]",
                g_old_count, g_scan_slices, (double)g_scan_bytes / (1024.0 * 1024.0), nproc,
                (unsigned long long)(now_mono_ms() - t_old));
    }

    ps5_notify("FlowDL: clique em Download", "Abrindo navegador para capturar o link direto...");
    ps5_open_browser_url(g_catch_page);

    if (nproc == 0) {
        uint64_t t_wait = now_mono_ms();
        while (nproc == 0 && (now_mono_ms() - t_wait) < 10000 && !g_catch_cancel) {
            usleep(400 * 1000);
            nproc = find_browser_procs(procs, CATCH_MAX_PROC);
        }
        if (nproc > 0) {
            usleep(800 * 1000);
            g_reading_old = 1;
            uint64_t t_old = now_mono_ms();
            for (int i = 0; i < nproc && !g_catch_cancel; i++) {
                do {
                    read_proc_slice(&procs[i]);
                } while (procs[i].at != 0 && !g_catch_cancel && (now_mono_ms() - t_old) < CATCH_OLD_MS);
            }
            g_reading_old = 0;
            log_msg("catch", "post-open snapshot: %d old link(s) across %d slice(s) (%.1f MB) in %d proc(s) [%llu ms]",
                    g_old_count, g_scan_slices, (double)g_scan_bytes / (1024.0 * 1024.0), nproc,
                    (unsigned long long)(now_mono_ms() - t_old));
        }
    }

    /* Reset read cursors so watching starts cleanly */
    for (int i = 0; i < nproc; i++) procs[i].at = 0;

    pthread_mutex_lock(&g_catch_mtx);
    strncpy(g_catch_status, "watching", sizeof(g_catch_status) - 1);
    pthread_mutex_unlock(&g_catch_mtx);

    uint64_t start_ms = now_mono_ms();
    bool found = false;

    while (!g_catch_cancel && g_running && (now_mono_ms() - start_ms) < CATCH_WATCH_MS && !found) {
        usleep(500 * 1000);
        int k = find_browser_procs(found_procs, CATCH_MAX_PROC);
        for (int i = 0; i < k; i++) {
            for (int j = 0; j < nproc; j++) {
                if (found_procs[i].pid == procs[j].pid && found_procs[i].started == procs[j].started) {
                    found_procs[i].at = procs[j].at;
                }
            }
        }
        memcpy(procs, found_procs, sizeof(procs));
        nproc = k;

        g_cand_count = 0;
        for (int i = 0; i < nproc && !g_catch_cancel; i++) {
            read_proc_slice(&procs[i]);
        }

        for (int sc = 2; sc >= 1 && !found && !g_catch_cancel; sc--) {
            for (int c = 0; c < g_cand_count && g_tries < CATCH_MAX_TRIES && !found && !g_catch_cancel; c++) {
                if (g_cands[c].score != sc) continue;
                if (sc == 1 && g_guesses >= CATCH_MAX_GUESSES) continue;

                uint64_t h = fnv1a_64(g_cands[c].url);
                SeenEntry *se = NULL;
                for (int s = 0; s < g_seen_count; s++) {
                    if (g_seen[s].hash == h) { se = &g_seen[s]; break; }
                }
                if (!se && g_seen_count < CATCH_MAX_SEEN) {
                    se = &g_seen[g_seen_count++];
                    se->hash = h;
                    se->tries = 0;
                    se->again_ms = 0;
                }
                if (!se) continue;

                g_tries++;
                if (sc == 1) g_guesses++;
                se->tries++;
                se->again_ms = (se->tries < 3) ? (now_mono_ms() + CATCH_RETRY_MS) : 0;

                char ref[MAX_REFERER_LEN];
                build_referer(g_catch_page, g_cands[c].url, ref, sizeof(ref));
                int64_t fsz = -1;
                int st = 0;
                log_msg("catch", "probe (score=%d, try=%d): %s", sc, g_tries, g_cands[c].url);
                if (engine_probe_is_file(g_cands[c].url, ref, &st, &fsz) && fsz >= CATCH_MIN_FILE) {
                    log_msg("catch", "FOUND direct file (%lld bytes, HTTP %d): %s",
                            (long long)fsz, st, g_cands[c].url);
                    mark_taken(g_catch_page, g_cands[c].url);
                    /* Mark inactive BEFORE queuing download so kernel_proc_copyout never overlaps */
                    pthread_mutex_lock(&g_catch_mtx);
                    strncpy(g_catch_status, "added", sizeof(g_catch_status) - 1);
                    g_catch_active = 0;
                    pthread_mutex_unlock(&g_catch_mtx);

                    engine_replace_url(g_catch_dl_id, g_cands[c].url);
                    ps5_notify("FlowDL: link capturado!", "Voltando ao painel e iniciando download...");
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
    log_msg("catch", "finished (found=%d, tries=%d, slices=%d)", found ? 1 : 0, g_tries, g_scan_slices);
    return NULL;
}

int catch_start(int dl_id, const char *page_url) {
    pthread_mutex_lock(&g_catch_mtx);
    if (g_catch_active) {
        pthread_mutex_unlock(&g_catch_mtx);
        return 0;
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
    pthread_attr_setstacksize(&attr, 128 * 1024);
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
