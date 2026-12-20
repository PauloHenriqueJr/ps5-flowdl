#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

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

int main(void) {
    mkdir(FLOWDL_DATA_DIR, 0777);
    int bfd = open("/data/flowdl/boot.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (bfd >= 0) {
        const char *m = "FlowDL v1.0.3 main() reached\n";
        write(bfd, m, strlen(m));
        close(bfd);
    }

    /* Try stopping any previous FlowDL instance gracefully before binding port */
    {
        size_t plen = 0;
        char *oldp = read_file_alloc(FLOWDL_PID_FILE, &plen);
        if (oldp) {
            int old_pid = atoi(oldp);
            free(oldp);
            if (old_pid > 0 && old_pid != (int)getpid()) {
                kill(old_pid, SIGTERM);
                usleep(300 * 1000);
                kill(old_pid, SIGKILL);
                usleep(200 * 1000);
            }
        }
    }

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
    pthread_create(&th_worker, NULL, engine_worker_thread, NULL);
    pthread_create(&th_server, NULL, http_server_thread, NULL);

    launcher_install_tile();

    while (g_running) {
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
