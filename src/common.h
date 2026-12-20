#ifndef FLOWDL_COMMON_H
#define FLOWDL_COMMON_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <pthread.h>

#define FLOWDL_VERSION      "1.0.17"
#define FLOWDL_PORT         8135
#define FLOWDL_TITLE_ID     "FLWD00001"
#define FLOWDL_DATA_DIR     "/data/flowdl"
#define FLOWDL_QUEUE_FILE   "/data/flowdl/queue.json"
#define FLOWDL_SETTINGS_FILE "/data/flowdl/settings.json"
#define FLOWDL_DEBRID_FILE  "/data/flowdl/debrid.json"
#define FLOWDL_LOG_FILE     "/data/flowdl/flowdl.log"
#define FLOWDL_PID_FILE     "/data/flowdl/flowdl.pid"
#define FLOWDL_STOP_FILE    "/data/flowdl/stop"

#define MAX_DOWNLOADS       64
#define MAX_CONNS           64
#define MAX_SAFE_WORKERS    16 /* Safe concurrent OS/TLS workers on PS5 payload process */
#define MAX_URL_LEN         2048
#define MAX_PATH_LEN        512
#define MAX_NAME_LEN        256
#define MAX_ERR_LEN         256
#define MAX_REFERER_LEN     512
#define MAX_REDIR_HOPS      8

#define IO_BUF_SIZE         (1 * 1024 * 1024) /* 1 MB sequential write buffer */
#define SEG_FLUSH_SIZE      (512 * 1024)      /* 512 KB per-worker flush burst */
#define RECV_CHUNK_SIZE     (128 * 1024)      /* 128 KB network read */
#define MIN_MULTI_SIZE      (4 * 1024 * 1024) /* 4 MB threshold for multi-conn */

typedef enum {
    DL_STATE_QUEUED = 0,
    DL_STATE_PROBING,
    DL_STATE_DOWNLOADING,
    DL_STATE_PAUSED,
    DL_STATE_DONE,
    DL_STATE_ERROR,
    DL_STATE_CANCELLED
} DlState;

typedef struct {
    int      id;
    char     url[MAX_URL_LEN];
    char     resolved_url[MAX_URL_LEN];
    char     dir[MAX_PATH_LEN];
    char     name[MAX_NAME_LEN];
    char     referer[MAX_REFERER_LEN];
    char     error[MAX_ERR_LEN];
    char     content_type[128];
    char     etag[128];

    int      requested_conns; /* 0 = auto (1 on USB, 4 on /data) */
    int      active_conns;
    bool     insecure;
    bool     is_usb;
    bool     accept_ranges;

    DlState  state;
    int64_t  total_size;      /* -1 if unknown */
    int64_t  downloaded;
    double   speed_bps;       /* bytes/sec */
    int64_t  created_at;
    int64_t  updated_at;

    /* Control flags (protected by g_mutex or atomic) */
    volatile int pause_req;
    volatile int cancel_req;
    volatile int delete_file_req;
    volatile int active_req_id; /* sceHttp request id for instant abort */
    volatile int worker_reqs[MAX_CONNS];
    bool     has_segments;
} DownloadItem;

typedef struct {
    char default_dir[MAX_PATH_LEN];
    int  default_conns_internal; /* default 4 */
    int  default_conns_usb;      /* default 1 (prevents exFAT/USB stall) */
    bool default_insecure;
    bool auto_resume_on_start;
    bool notify_toast;
} AppSettings;

extern pthread_mutex_t g_mutex;
extern DownloadItem    g_items[MAX_DOWNLOADS];
extern int             g_item_count;
extern int             g_next_id;
extern AppSettings     g_settings;
extern volatile int    g_running;
extern volatile int    g_active_dl_id;
extern char            g_local_ip[64];

/* util.c */
void    log_msg(const char *tag, const char *fmt, ...);
void    ensure_dir_recursive(const char *path);
int     write_file_atomic(const char *path, const char *data, size_t len);
char   *read_file_alloc(const char *path, size_t *out_len);
bool    is_usb_path(const char *path);
int     get_disk_space(const char *path, int64_t *total_bytes, int64_t *free_bytes);
void    sanitize_filename(char *name);
void    url_decode(char *dst, const char *src, size_t dst_sz);
void    extract_filename_from_url(const char *url, char *out, size_t out_sz);
void    extract_filename_from_cd(const char *header_val, char *out, size_t out_sz);
void    json_escape(char *dst, size_t dst_sz, const char *src);
int     json_get_string(const char *json, const char *key, char *out, size_t out_sz);
int     json_get_int(const char *json, const char *key, int default_val);
int64_t json_get_int64(const char *json, const char *key, int64_t default_val);
bool    json_get_bool(const char *json, const char *key, bool default_val);
void    detect_local_ip(char *out, size_t out_sz);
void    ps5_notify(const char *title, const char *body);
const char *state_to_str(DlState st);
DlState str_to_state(const char *s);
int64_t now_epoch_sec(void);
uint64_t now_mono_ms(void);

/* engine.c */
int     engine_init(void);
void    engine_term(void);
void    queue_load(void);
void    queue_save_locked(void);
void    settings_load(void);
void    settings_save_locked(void);
int     engine_add_download(const char *url, const char *dir, const char *name,
                            const char *referer, int conns, bool insecure);
int     engine_pause_download(int id);
int     engine_resume_download(int id);
int     engine_retry_download(int id);
int     engine_replace_url(int id, const char *new_url);
int     engine_delete_download(int id, bool delete_file);
void   *engine_worker_thread(void *arg);

/* server.c */
void   *http_server_thread(void *arg);

/* launcher.c */
int     launcher_install_tile(void);

/* debrid.c */
typedef struct {
    char torbox_key[256];
    char realdebrid_key[256];
    char alldebrid_key[256];
    char premiumize_key[256];
    char active_provider[32];
} DebridConfig;

extern DebridConfig g_debrid;
void    debrid_load(void);
void    debrid_save(void);
int     debrid_unrestrict(const char *provider, const char *link,
                          char *out_url, size_t out_url_sz,
                          char *out_name, size_t out_name_sz,
                          char *out_err, size_t out_err_sz);
int     engine_http_get_text(const char *url, const char *auth_bearer,
                             char *out_buf, size_t out_sz, int *out_status);
int     engine_http_post_form(const char *url, const char *auth_bearer,
                              const char *content_type, const char *body,
                              char *out_buf, size_t out_sz, int *out_status);
bool    engine_probe_is_file(const char *url, const char *referer, int *out_status, int64_t *out_size);

/* catch.c */
int     ps5_open_browser_url(const char *url);
int     catch_start(int dl_id, const char *page_url);
void    catch_cancel(void);
bool    catch_is_active(void);
const char *catch_status_str(void);

#endif
