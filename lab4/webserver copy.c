#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

enum { PORT = 8080 };
static int log_fd;

static void log_error(const char *operation)
{
    dprintf(log_fd, "[%d] %s: %s\n", getpid(), operation, strerror(errno));
}

static int startup_error(const char *operation)
{
    int error = errno;
    log_error(operation);
    fprintf(stderr, "%s: %s\n", operation, strerror(error));
    return EXIT_FAILURE;
}

static int send_headers(int client, const char *status, const char *type, off_t size)
{
    char headers[256];
    int length = snprintf(headers, sizeof headers,
                          "HTTP/1.0 %s\r\n"
                          "Content-Type: %s\r\n"
                          "Content-Length: %lld\r\n"
                          "%sConnection: close\r\n\r\n",
                          status, type, (long long)size,
                          strncmp(status, "405 ", 4) == 0 ? "Allow: GET\r\n" : "");

    // Даже короткий заголовок send() может передать частями.
    for (int sent = 0; sent < length;) {
        ssize_t count = send(client, headers + sent, (size_t)(length - sent), 0);
        if (count <= 0) {
            log_error("send");
            return -1;
        }
        sent += (int)count;
    }
    dprintf(log_fd, "[%d] HTTP %s\n", getpid(), status);
    return 0;
}

static void send_error(int client, const char *status)
{
    send_headers(client, status, "text/plain", 0);
}

static const char *content_type(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (ext && strcmp(ext, ".txt") == 0)
        return "text/plain; charset=utf-8";
    if (ext && strcmp(ext, ".png") == 0)
        return "image/png";
    return "application/octet-stream";
}

static void handle_client(int client, int root)
{
    const struct timeval timeout = { .tv_sec = 10 };
    if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) < 0) {
        log_error("setsockopt SO_RCVTIMEO");
        return;
    }

    char request[4096];
    char *line_end = NULL;
    size_t used = 0;
    // TCP может доставить один запрос несколькими порциями.
    while (used < sizeof request - 1) {
        ssize_t count = recv(client, request + used, sizeof request - 1 - used, 0);
        if (count <= 0) {
            if (count < 0)
                log_error("recv");
            return;
        }
        used += (size_t)count;
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n")) {
            line_end = strstr(request, "\r\n");
            break;
        }
    }
    if (!line_end) {
        send_error(client, "400 Bad Request");
        return;
    }
    *line_end = '\0';

    char *target = strchr(request, ' ');
    if (!target) {
        send_error(client, "400 Bad Request");
        return;
    }
    *target++ = '\0';
    char *version = strchr(target, ' ');
    if (!version || target[0] != '/' ||
        (strcmp(version, " HTTP/1.0") != 0 && strcmp(version, " HTTP/1.1") != 0)) {
        send_error(client, "400 Bad Request");
        return;
    }
    *version = '\0';
    if (strcmp(request, "GET") != 0) {
        send_error(client, "405 Method Not Allowed");
        return;
    }

    char *query = strchr(target, '?');
    if (query)
        *query = '\0';
    const char *name = target + 1;
    // Раздаём обычные файлы из files. Вложенные пути и ссылки запрещены.
    if (!*name || name[0] == '.' || strchr(name, '/')) {
        send_error(client, "404 Not Found");
        return;
    }
    int file = openat(root, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (file < 0) {
        if (errno != ENOENT)
            log_error("openat");
        send_error(client, "404 Not Found");
        return;
    }

    struct stat info;
    if (fstat(file, &info) < 0) {
        log_error("fstat");
        send_error(client, "500 Internal Server Error");
    } else if (!S_ISREG(info.st_mode)) {
        send_error(client, "404 Not Found");
    } else if (send_headers(client, "200 OK", content_type(name), info.st_size) == 0 &&
               info.st_size > 0) {
        // macOS передаёт байты файла сразу из его дескриптора в сокет.
        off_t sent = info.st_size;
        if (sendfile(file, client, 0, &sent, NULL, 0) < 0)
            log_error("sendfile");
        else if (sent != info.st_size)
            dprintf(log_fd, "[%d] file ended before Content-Length\n", getpid());
    }
    close(file);
}

int main(void)
{
    log_fd = open("webserver.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (log_fd < 0) {
        perror("webserver.log");
        return EXIT_FAILURE;
    }
    int root = open("files", O_RDONLY | O_DIRECTORY);
    if (root < 0)
        return startup_error("open files");

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0)
        return startup_error("socket");
    const int reuse = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0)
        return startup_error("setsockopt SO_REUSEADDR");
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(PORT),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK)
    };
    if (bind(listener, (const struct sockaddr *)&address, sizeof address) < 0)
        return startup_error("bind");
    if (listen(listener, SOMAXCONN) < 0)
        return startup_error("listen");

    // ОС сама убирает завершившихся потомков. Обрыв связи даёт EPIPE.
    if (signal(SIGCHLD, SIG_IGN) == SIG_ERR || signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        return startup_error("signal");
    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0)
        return startup_error("open /dev/null");
    pid_t pid = fork();
    if (pid < 0)
        return startup_error("fork daemon");
    if (pid > 0) {
        printf("%d\n", pid);
        return EXIT_SUCCESS;
    }
    if (setsid() < 0 || chdir("/") < 0 ||
        dup2(null_fd, STDIN_FILENO) < 0 || dup2(null_fd, STDOUT_FILENO) < 0 ||
        dup2(null_fd, STDERR_FILENO) < 0)
        return startup_error("detach");
    close(null_fd);
    dprintf(log_fd, "[%d] listening on 127.0.0.1:%d\n", getpid(), PORT);

    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            log_error("accept");
            return EXIT_FAILURE;
        }

        pid_t worker = fork();
        if (worker == 0) {
            close(listener);
            handle_client(client, root);
            close(client);
            _exit(EXIT_SUCCESS);
        }
        if (worker < 0)
            log_error("fork client");
        close(client);
    }
}
