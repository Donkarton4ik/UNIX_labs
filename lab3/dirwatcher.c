#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t got_sighup, got_sigterm;
static int is_daemon;

// Уже встреченные папки: опустевшая старая папка не считается новой.
typedef struct Directory {
    char path[PATH_MAX]; // текущий путь
    ino_t inode; // inode
    dev_t device; // идентификатор устройства, на котором находится папка
    struct Directory *next; // указатель на следующую запомненную папку
} Directory;

//все запомненные директории
static Directory *known_dirs;
// флаг, разрешающий сообщения о новых пустых папках
static int report_new_directories;

// ф-ция определяет новая ли папка 
static int remember_directory(const char *path, const struct stat *cheking_directory_stat){
    Directory *dir;
    for (dir = known_dirs; dir != NULL; dir = dir->next) {
        // сравниваем путь проверяемой папки с запомненными (проверяем равеноствоа)
        if (!strcmp(dir->path, path)) {
            int is_new = dir->inode != cheking_directory_stat->st_ino || dir->device != cheking_directory_stat->st_dev;
            dir->inode = cheking_directory_stat->st_ino;
            dir->device = cheking_directory_stat->st_dev;
            return is_new;
        }
    }
    dir = malloc(sizeof *dir);
    if (!dir) return -1;
    strcpy(dir->path, path);
    dir->inode = cheking_directory_stat->st_ino;
    dir->device = cheking_directory_stat->st_dev;
    dir->next = known_dirs;
    known_dirs = dir;
    return 1;
}

// Ошибка всегда попадает в syslog, а до fork ещё выводится в терминал
static void log_error(const char* format, ...){
    va_list args;

    va_start(args, format);
    vsyslog(LOG_ERR, format, args);
    va_end(args);

    if (!is_daemon) {
        va_start(args, format);
        vfprintf(stderr, format, args);
        va_end(args);
        fputc('\n', stderr);
    }
}

static void signal_handler(int sig){
    if (sig == SIGHUP) got_sighup = 1;
    else got_sigterm = 1;
}

// Чтение конфига
static int load_config(const char* config_path, char* watch_dir, int* check_interval){
    char line[PATH_MAX] = "";
    char raw_dir[PATH_MAX] = "";
    int parsed_interval = 0;
    FILE* config_file = fopen(config_path, "r");

    if (!config_file) { 
        log_error("config %s: %s", config_path, strerror(errno)); 
        return -1;
    }
    while (fgets(line, sizeof line, config_file)) {
        if (sscanf(line, " directory = %1023[^\n]", raw_dir) == 1)
            raw_dir[strcspn(raw_dir, "\r\n")] = '\0';
        sscanf(line, " interval = %d", &parsed_interval);
    }

    fclose(config_file);

    if (parsed_interval < 1) { 
        log_error("config: 'interval' is missing or invalid"); 
        return -1;
    }
    if (!raw_dir[0]) {
        log_error("config: 'directory' is missing");
        return -1;
    }
    // Принимаем только абсолютный путь. Каталог может пока не существовать.
    if (raw_dir[0] != '/') {
        log_error("config: 'directory' must be an absolute path");
        return -1;
    }
    int length = snprintf(watch_dir, PATH_MAX, "%s", raw_dir);
    if (length >= PATH_MAX) {
        log_error("config: directory path is too long");
        return -1;
    }
    *check_interval = parsed_interval;
    return 0;
}

// Для папок логируется только первое обнаружение пустой папки.
static int scan_dir(const char* dir_path, time_t since, time_t until, int* changes_count){
    struct dirent* entry; // указатель для чтения файлов и папок из потока каталога
    struct stat file_stat;
    char path[PATH_MAX];
    DIR* dir_stream;
    struct stat dir_stat;
    int empty = 1;

    if (!(dir_stream = opendir(dir_path))) return -1;
    // dirfd получает файловый дескриптор папки, ранее открытой через opendir()
    if (fstat(dirfd(dir_stream), &dir_stat) < 0) {
        closedir(dir_stream);
        return -1;
    }
    
    // поэлементное чтение папки
    while ((entry = readdir(dir_stream))) {
        // пропускаем . и ..
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        empty = 0;
        // формируем полный путь, т.к. entry возвращает только имя файла
        if (snprintf(path, sizeof path, "%s/%s", dir_path, entry->d_name) >= (int)sizeof path) {
            closedir(dir_stream);
            errno = ENAMETOOLONG;
            return -1;
        }
        // если файл исчез во время обхода
        if (lstat(path, &file_stat) < 0) continue;
        // S_ISDIR проверяет, является ли найденный элемент директорией
        if (S_ISDIR(file_stat.st_mode)) {
            if (scan_dir(path, since, until, changes_count) < 0) syslog(LOG_WARNING, "no access: %s", path);
        } else if (S_ISREG(file_stat.st_mode) &&
                   ((file_stat.st_mtime >= since && file_stat.st_mtime < until) ||
                    (file_stat.st_ctime >= since && file_stat.st_ctime < until))) {
            syslog(LOG_INFO, "changed: %s", path);
            (*changes_count)++;
        }
    }
    closedir(dir_stream);
    int is_new = remember_directory(dir_path, &dir_stat);
    if (is_new < 0) return -1;
    if (is_new && empty && report_new_directories) {
        syslog(LOG_INFO, "created empty directory: %s", dir_path);
        (*changes_count)++;
    }
    return 0;
}

int main(int argc, char **argv){
    char config_path[PATH_MAX], watch_dir[PATH_MAX], new_watch_dir[PATH_MAX];
    int check_interval, new_interval, changes_count, dir_accessible = 1;
    time_t last_check, scan_started;

    // инициализация журнала
    openlog("dirwatcher", LOG_PID, LOG_DAEMON);
    // конфиг проверяем до fork, чтобы ошибка была видна в терминале
    if (!realpath(argc > 1 ? argv[1] : "/etc/dirwatcher.conf", config_path)) {
        log_error("config: %s", strerror(errno));
        return EXIT_FAILURE;
    }
    if (load_config(config_path, watch_dir, &check_interval) < 0) return EXIT_FAILURE;

    // Существующие папки запоминаем без сообщений об их создании.
    changes_count = 0;
    scan_started = time(NULL);
    scan_dir(watch_dir, scan_started, scan_started, &changes_count);
    // флаг, разрешающий сообщения о новых пустых папках
    report_new_directories = 1;

    
    switch (fork()) {
        case -1: 
            log_error("fork: %s", strerror(errno));
            return EXIT_FAILURE;
        // дочерний
        case 0: 
            break;
        // родительский процесс
        default:
            exit(EXIT_SUCCESS);
    }

    is_daemon = 1;
    umask(0);

    // создаем новую сессию и меняем дирикторию на корневую
    if (setsid() < 0 || chdir("/") < 0) { 
        log_error("setsid/chdir: %s", strerror(errno)); 
        exit(EXIT_FAILURE); 
    }

    close(STDIN_FILENO); 
    close(STDOUT_FILENO); 
    close(STDERR_FILENO);

    signal(SIGHUP, signal_handler);
    signal(SIGTERM, signal_handler);

    syslog(LOG_INFO, "started: dir=%s interval=%d", watch_dir, check_interval);
    last_check = time(NULL);
    while (!got_sigterm) {
        // SIGHUP -> перечитать конфиг
        if (got_sighup) {
            got_sighup = 0;
            if (load_config(config_path, new_watch_dir, &new_interval) == 0) {
                strcpy(watch_dir, new_watch_dir); 
                check_interval = new_interval;
                syslog(LOG_INFO, "config reloaded: dir=%s interval=%d", watch_dir, check_interval);
            } else syslog(LOG_ERR, "reload failed, keeping old settings");
        }

        scan_started = time(NULL);
        changes_count = 0;
        // папка удалена или пропали права (но данная проблема может решиться через некоторое время)
        if (scan_dir(watch_dir, last_check, scan_started, &changes_count) < 0) {
            if (dir_accessible) log_error("cannot scan %s: %s", watch_dir, strerror(errno));
            dir_accessible = 0;
        } else {
            // каталог снова доступен 
            if (!dir_accessible) syslog(LOG_NOTICE, "%s is available again", watch_dir);
            dir_accessible = 1;
            //if (!changes_count) syslog(LOG_INFO, "no changes");
            last_check = scan_started;
        }

        sleep(check_interval);
    }

    syslog(LOG_INFO, "SIGTERM received, exiting");
    while (known_dirs) {
        Directory *next = known_dirs->next;
        free(known_dirs);
        known_dirs = next;
    }
    closelog();
    return EXIT_SUCCESS;
}
