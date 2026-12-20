#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
DownloadItem    g_items[MAX_DOWNLOADS];
int             g_item_count = 0;
int             g_next_id = 1;
AppSettings     g_settings;
volatile int    g_running = 1;
volatile int    g_active_dl_id = -1;
char            g_local_ip[64] = "127.0.0.1";

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static int process_name(pid_t pid, char *out, size_t n) {
    unsigned char buf[4096];
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
    size_t sz = sizeof(buf);
    if (sysctl(mib, 4, buf, &sz, NULL, 0) != 0 || sz < 447 + 20) return 0;
    snprintf(out, n, "%.19s", (const char *)buf + 447);
    return out[0] != 0;
}

static void replace_running_copy(void) {
    int sfd = open(FLOWDL_STOP_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (sfd >= 0) close(sfd);

    size_t plen = 0;
    char *oldp = read_file_alloc(FLOWDL_PID_FILE, &plen);
    if (oldp) {
        pid_t old = (pid_t)atoi(oldp);
        free(oldp);
        if (old > 1 && old != getpid() && kill(old, 0) == 0) {
            char mine[24] = "", theirs[24] = "";
            int named = process_name(getpid(), mine, sizeof(mine)) &&
                        process_name(old, theirs, sizeof(theirs));
            if (named && strcmp(mine, theirs) == 0) {
                int t = 0;
                for (; t < 60 && kill(old, 0) == 0; t++) usleep(100 * 1000);
                if (kill(old, 0) == 0) {
                    kill(old, SIGKILL);
                    usleep(300 * 1000);
                }
            }
        }
    }
    unlink(FLOWDL_STOP_FILE);
}

int main(void) {
    mkdir(FLOWDL_DATA_DIR, 0777);
    int bfd = open("/data/flowdl/boot.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (bfd >= 0) {
        const char *m = "FlowDL v1.0.18 main() reached\n";
        write(bfd, m, strlen(m));
        close(bfd);
    }

    replace_running_copy();

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    ensure_dir_recursive(FLOWDL_DATA_DIR);
    ensure_dir_recursive("/data/downloads");

    char pid_str[32];
    int pn = snprintf(pid_str, sizeof(pid_str), "%d\n", (int)getpid());
    write_file_atomic(FLOWDL_PID_FILE, pid_str, (size_t)pn);

    detect_local_ip(g_local_ip, sizeof(g_local_ip));
    log_msg("main", "========================================");
    log_msg("main", "FlowDL v%s starting on %s:%d (pid %d)",
            FLOWDL_VERSION, g_local_ip, FLOWDL_PORT, (int)getpid());

    settings_load();
    debrid_load();
    queue_load();

    if (engine_init() != 0) {
        log_msg("main", "FATAL: engine_init failed");
        return 1;
    }

    char toast_body[160];
    snprintf(toast_body, sizeof(toast_body), "Painel em http://%s:%d", g_local_ip, FLOWDL_PORT);
    ps5_notify("FlowDL ativo", toast_body);

    pthread_t th_worker, th_server;
    pthread_attr_t pattr;
    pthread_attr_init(&pattr);
    pthread_attr_setstacksize(&pattr, 512 * 1024);
    pthread_create(&th_worker, &pattr, engine_worker_thread, NULL);
    pthread_create(&th_server, &pattr, http_server_thread, NULL);
    pthread_attr_destroy(&pattr);

    launcher_install_tile();

    while (g_running) {
        if (access(FLOWDL_STOP_FILE, F_OK) == 0) {
            log_msg("main", "stop flag detected, exiting cleanly");
            g_running = 0;
            break;
        }
        sleep(1);
    }

    log_msg("main", "shutting down...");
    pthread_join(th_server, NULL);
    pthread_join(th_worker, NULL);
    engine_term();
    unlink(FLOWDL_PID_FILE);
    log_msg("main", "FlowDL stopped cleanly");
    return 0;
}
