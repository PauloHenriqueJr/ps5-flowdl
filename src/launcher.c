#include "common.h"
#include "icon_png.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

int sceAppInstUtilInitialize(void);
int sceAppInstUtilAppInstallTitleDir(const char *titleId, const char *installPath, void *reserved);

static int write_raw_file(const char *path, const void *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    const unsigned char *p = (const unsigned char *)data;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n <= 0) {
            close(fd);
            return -1;
        }
        done += (size_t)n;
    }
    fsync(fd);
    close(fd);
    return 0;
}

int launcher_install_tile(void) {
    char base_dir[128];
    char sys_dir[128];
    char param_path[160];
    char icon_path[160];

    snprintf(base_dir, sizeof(base_dir), "/user/app/%s", FLOWDL_TITLE_ID);
    snprintf(sys_dir, sizeof(sys_dir), "%s/sce_sys", base_dir);
    snprintf(param_path, sizeof(param_path), "%s/param.json", sys_dir);
    snprintf(icon_path, sizeof(icon_path), "%s/icon0.png", sys_dir);

    ensure_dir_recursive(sys_dir);

    char param_json[512];
    int plen = snprintf(param_json, sizeof(param_json),
        "{\"titleId\":\"%s\",\"applicationCategoryType\":65536,"
        "\"deeplinkUri\":\"http://127.0.0.1:%d/\","
        "\"localizedParameters\":{"
          "\"defaultLanguage\":\"pt-BR\","
          "\"en-US\":{\"titleName\":\"FlowDL\"},"
          "\"pt-BR\":{\"titleName\":\"FlowDL\"}"
        "}}",
        FLOWDL_TITLE_ID, FLOWDL_PORT);

    if (plen <= 0 || write_raw_file(param_path, param_json, (size_t)plen) != 0) {
        log_msg("launcher", "failed to write %s", param_path);
        return -1;
    }
    if (write_raw_file(icon_path, FLOWDL_ICON_PNG, FLOWDL_ICON_PNG_LEN) != 0) {
        log_msg("launcher", "failed to write %s", icon_path);
        return -1;
    }

    int err = sceAppInstUtilInitialize();
    if (err != 0) {
        log_msg("launcher", "sceAppInstUtilInitialize: 0x%x (continuing)", (unsigned)err);
    }
    err = sceAppInstUtilAppInstallTitleDir(FLOWDL_TITLE_ID, "/user/app/", NULL);
    if (err == 0) {
        log_msg("launcher", "tile %s installed in Media tab (http://127.0.0.1:%d/)",
                FLOWDL_TITLE_ID, FLOWDL_PORT);
    } else {
        log_msg("launcher", "tile %s register returned 0x%x (may already exist)",
                FLOWDL_TITLE_ID, (unsigned)err);
    }
    return 0;
}
