/* dirwatch - демон: раз в check_interval секунд проверяет каталог (рекурсивно)
 * на модификации и пишет результат в syslog.
 * Сборка: gcc -Wall -Wextra -o dirwatch dirwatch.c
 * Запуск: ./dirwatch [конфиг]   (по умолчанию /etc/dirwatch.conf)
 * Конфиг: directory = /путь
 *         interval  = 30
 * SIGHUP - перечитать конфиг, SIGTERM - записать в журнал и выйти. */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t got_sighup, got_sigterm;
static int is_daemon;

/* ошибка: в syslog, а до fork ещё и в терминал */
#define ERR(...) do { syslog(LOG_ERR, __VA_ARGS__); \
    if (!is_daemon) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void signal_handler(int sig){
    if (sig == SIGHUP) got_sighup = 1;
    else got_sigterm = 1;
}

/* Читает конфиг. При любой ошибке выходные параметры не трогает. */
static int load_config(const char *config_path, char *watch_dir, int *check_interval){
    char line[PATH_MAX + 32], raw_dir[PATH_MAX] = "";
    int parsed_interval = 0;
    FILE *config_file = fopen(config_path, "r");
    DIR *dir_stream;

    if (!config_file) { ERR("config %s: %s", config_path, strerror(errno)); return -1; }
    while (fgets(line, sizeof line, config_file)) {
        sscanf(line, " directory = %4095[^\n]", raw_dir);
        sscanf(line, " interval = %d", &parsed_interval);
    }
    fclose(config_file);
    if (parsed_interval < 1) { ERR("config: 'interval' is missing or invalid"); return -1; }
    /* realpath: путь нужен абсолютный, т.к. дальше chdir("/") */
    if (!realpath(raw_dir, watch_dir)) { ERR("config: directory '%s': %s", raw_dir, strerror(errno)); return -1; }
    if (!(dir_stream = opendir(watch_dir))) { ERR("config: cannot open %s: %s", watch_dir, strerror(errno)); return -1; }
    closedir(dir_stream);
    *check_interval = parsed_interval;
    return 0;
}

/* Логирует всё, что изменено начиная с момента since. Возвращает -1, если dir_path недоступен. */
static int scan_dir(const char *dir_path, time_t since, int *changes_count){
    struct dirent *entry;
    struct stat file_stat;
    char path[PATH_MAX];
    DIR *dir_stream;

    if (stat(dir_path, &file_stat) < 0 || !(dir_stream = opendir(dir_path))) return -1;
    if (file_stat.st_mtime >= since) { syslog(LOG_INFO, "changed: %s/ (files added/removed)", dir_path); (*changes_count)++; }
    while ((entry = readdir(dir_stream))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        snprintf(path, sizeof path, "%s/%s", dir_path, entry->d_name);
        if (lstat(path, &file_stat) < 0) continue;       /* файл исчез во время обхода */
        if (S_ISDIR(file_stat.st_mode)) {
            if (scan_dir(path, since, changes_count) < 0) syslog(LOG_WARNING, "no access: %s", path);
        } else if (file_stat.st_mtime >= since) {
            syslog(LOG_INFO, "changed: %s", path); (*changes_count)++;
        }
    }
    closedir(dir_stream);
    return 0;
}

int main(int argc, char **argv){
    char config_path[PATH_MAX], watch_dir[PATH_MAX], new_watch_dir[PATH_MAX];
    int check_interval, new_interval, changes_count, dir_accessible = 1;
    time_t last_check, scan_started;

    openlog("dirwatch", LOG_PID, LOG_DAEMON);
    /* конфиг проверяем до fork, чтобы ошибку увидели в терминале */
    if (!realpath(argc > 1 ? argv[1] : "/etc/dirwatch.conf", config_path)) {
        ERR("config: %s", strerror(errno)); return EXIT_FAILURE;
    }
    if (load_config(config_path, watch_dir, &check_interval) < 0) return EXIT_FAILURE;

    /* --- структура демона из лекции --- */
    switch (fork()) {
    case -1: ERR("fork: %s", strerror(errno)); return EXIT_FAILURE;
    case 0:  break;
    default: exit(EXIT_SUCCESS);
    }
    is_daemon = 1;
    umask(0);
    if (setsid() < 0 || chdir("/") < 0) { ERR("setsid/chdir: %s", strerror(errno)); exit(EXIT_FAILURE); }
    close(STDIN_FILENO); close(STDOUT_FILENO); close(STDERR_FILENO);
    signal(SIGHUP, signal_handler);
    signal(SIGTERM, signal_handler);

    syslog(LOG_INFO, "started: dir=%s interval=%d", watch_dir, check_interval);
    last_check = time(NULL);
    while (!got_sigterm) {
        if (got_sighup) {                                /* SIGHUP: перечитать конфиг */
            got_sighup = 0;
            if (load_config(config_path, new_watch_dir, &new_interval) == 0) {
                strcpy(watch_dir, new_watch_dir); check_interval = new_interval;
                syslog(LOG_INFO, "config reloaded: dir=%s interval=%d", watch_dir, check_interval);
            } else syslog(LOG_ERR, "reload failed, keeping old settings");
        }
        scan_started = time(NULL); changes_count = 0;
        if (scan_dir(watch_dir, last_check, &changes_count) < 0) {   /* каталог пропал / нет прав */
            if (dir_accessible) ERR("cannot scan %s: %s", watch_dir, strerror(errno));
            dir_accessible = 0;                          /* last_check не двигаем: после возврата отчитаемся за весь простой */
        } else {
            if (!dir_accessible) syslog(LOG_NOTICE, "%s is available again", watch_dir);
            dir_accessible = 1;
            if (!changes_count) syslog(LOG_INFO, "no changes");
            last_check = scan_started;
        }
        sleep(check_interval);                           /* прерывается сигналом */
    }
    syslog(LOG_INFO, "SIGTERM received, exiting");
    return EXIT_SUCCESS;
}