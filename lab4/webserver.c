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

static void log_error(const char *operation){
    dprintf(log_fd, "[%d] %s: %s\n", getpid(), operation, strerror(errno));
}

static int startup_error(const char *operation){
    int error = errno;
    log_error(operation);
    fprintf(stderr, "%s: %s\n", operation, strerror(error));
    return EXIT_FAILURE;
}

static int send_headers(int client, const char *status, const char *type, off_t size){
    int result = dprintf(client, "HTTP/1.0 %s\r\nContent-Type: %s\r\n"
                         "Content-Length: %lld\r\n%sConnection: close\r\n\r\n",
                         status, type, (long long)size,
                         strncmp(status, "405 ", 4) == 0 ? "Allow: GET\r\n" : "");
    if (result < 0)
        log_error("send headers");
    else
        dprintf(log_fd, "[%d] HTTP %s\n", getpid(), status);
    return result;
}

static void send_error(int client, const char *status){
    send_headers(client, status, "text/plain", 0);
}

static const char *content_type(const char *name){
    // strrchr() ищет последнюю точку в имени файла
    const char *ext = strrchr(name, '.');
    if (ext && strcmp(ext, ".txt") == 0)
        return "text/plain; charset=utf-8";
    if (ext && strcmp(ext, ".png") == 0)
        return "image/png";
    return "application/octet-stream";
}

static void handle_client(int client){
    // ставим таймаут чтения сокета клиента в 10сек (клиент подключился, но запрос не прислал)
    const struct timeval timeout = { .tv_sec = 10 };
    // timeout для recv
    if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) < 0) {
        log_error("setsockopt SO_RCVTIMEO");
        return;
    }

    char request[4096]; // буфер для принятых байтов
    size_t used = 0; // сколько байт уже записано
    char *headers_end = NULL;
    // TCP может доставить один запрос несколькими порциями.
    while (!headers_end && used < sizeof request - 1) {
        // recv() читает данные из сокета и записывает их в массив
        ssize_t count = recv(client, request + used, sizeof request - 1 - used, 0);

        if (count < 0) {
            log_error("recv");
            return;
        }
        // Клиент закончил передачу данных
        if (count == 0) return;

        used += (size_t)count;
        request[used] = '\0';
        // strstr() ищет первое вхождение одной строки внутри другой
        headers_end = strstr(request, "\r\n\r\n");
    }
    if (!headers_end) {
        send_error(client, "400 Bad Request");
        return;
    }
    *strstr(request, "\r\n") = '\0';


    // разбираем первую строку на 3 части
    char *version = request;
    // strsep находит ближайший пробел, заменяет его на '\0' и передвигает version на следующий символ
    const char *method = strsep(&version, " "); // получаем метод
    char *target = strsep(&version, " "); // имя файла 
    if (!target || target[0] != '/' || !version ||
        (strcmp(version, "HTTP/1.0") != 0 && strcmp(version, "HTTP/1.1") != 0)) {
        send_error(client, "400 Bad Request");
        return;
    }
    if (strcmp(method, "GET") != 0) {
        send_error(client, "405 Method Not Allowed");
        return;
    }


    const char *name = target + 1; // скипаем /
    // Вложенные пути и ссылки запрещены
    if (!*name || name[0] == '.' || strchr(name, '/')) {
        send_error(client, "404 Not Found");
        return;
    }
    // O_RDONLY открывает файл только для чтения
    // O_NOFOLLOW отклоняет символическую ссылку
    // O_NONBLOCK открывает именованный канал без ожидания процесса, который откроет его на запись
    int file = open(name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (file < 0) {
        if (errno != ENOENT)
            log_error("open file");
        send_error(client, "404 Not Found");
        return;
    }

    struct stat info;
    if (fstat(file, &info) < 0) {
        log_error("fstat");
        send_error(client, "500 Internal Server Error");
    } else if (!S_ISREG(info.st_mode)) { // S_ISREG проверяет что мы открываем файл
        send_error(client, "404 Not Found");
    } else if (send_headers(client, "200 OK", content_type(name), info.st_size) >= 0 &&
               info.st_size > 0) {
        // macOS передаёт байты файла сразу из его дескриптора в сокет
        off_t sent = info.st_size;
        // отправляем тело
        if (sendfile(file, client, 0, &sent, NULL, 0) < 0)
            log_error("sendfile");
        else if (sent != info.st_size)
            dprintf(log_fd, "[%d] file ended before Content-Length\n", getpid());
    }
    close(file);
}

int main(void){
    // O_WRONLY открывает файл для записи
    // O_CREAT создаёт файл, если его ещё нет
    // O_APPEND добавляет каждую запись в конец файла
    // 0644 при создании даёт владельцу чтение и запись, остальным чтение
    log_fd = open("webserver.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (log_fd < 0) {
        // печатает в stderr имя файла и причину ошибки из errno
        perror("webserver.log");
        return 1;
    }
    // меняем текущий рабочий каталог на files
    if (chdir("files") < 0)
        return startup_error("chdir files");

    // socket() создаёт сокет и возвращает его дескриптор
    // AF_INET выбирает семейство адресов IPv4
    // SOCK_STREAM задает поток байтов с установлением соединения
    // 0 выбирает протокол по умолчанию для этой комбинации, здесь TCP
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0)
        return startup_error("socket");
    
    const int reuse = 1;
    // setsockopt меняет настройки созданного сокета
    // SOL_SOCKET (ищем опицию на уровне сокета); SO_REUSEADDR (устанавливаем единицу чтобы при перезапуске сервер мог привязаться к тому же адресу и порту, пока старые соединения в Time wait)
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0)
        return startup_error("setsockopt SO_REUSEADDR");
    // структура с адресом и портом
    const struct sockaddr_in address = {
        .sin_family = AF_INET, // IPv4
        // htons переводит 16-битное число из обычного little endian в big endian для сети
        .sin_port = htons(PORT), 
        .sin_addr.s_addr = htonl(INADDR_ANY) // INADDR_ANY = 0.0.0.0 (любой в локальной подсети)
    };


    // bind привязывает сокет к указанному адресу и порту
    if (bind(server_fd, (const struct sockaddr *)&address, sizeof address) < 0)
        return startup_error("bind");
    // listen переводит сокет в режим прослушивания
    // SOMAXCONN размер очереди соединений ожидающих accept
   if (listen(server_fd, SOMAXCONN) < 0)
        return startup_error("listen");

    // SIG_IGN - игнорирование сигнала
    // SIGCHLD - потому что нам не нужен код завершения каждого дочернего процесса
    signal(SIGCHLD, SIG_IGN);
    // SIGPIPE может возникнуть при записи после разрыва соединения
    // Игнорируем его, чтобы получить ошибку EPIPE и штатно закрыть сокет
    signal(SIGPIPE, SIG_IGN);

    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0)
        return startup_error("open /dev/null");

    // создаем дочерний процесс
    pid_t pid = fork();
    if (pid < 0)
        return startup_error("fork daemon");
    if (pid > 0) {
        // родительский процесс
        printf("child pid: %d\n", pid);
        return EXIT_SUCCESS;
    }
    // setsid создает новый сеанс
    if (setsid() < 0 ||
        // dup2 перенаправляет стандартные потоки в уже открытый /dev/null
        dup2(null_fd, STDIN_FILENO) < 0 || dup2(null_fd, STDOUT_FILENO) < 0 ||
        dup2(null_fd, STDERR_FILENO) < 0)
        return startup_error("detach");
    close(null_fd);
    dprintf(log_fd, "[%d] listening on 0.0.0.0:%d\n", getpid(), PORT);

    for (;;) {
        // accept ждет подключения и возвращает дискриптор сокета для общения с клиентом
        int client = accept(server_fd, NULL, NULL);
        if (client < 0) {
            // EINTR означает, что ожидание прервал сигнал, а ECONNABORTED — что подключение сорвалось до прихода результата accept
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            log_error("accept");
            return EXIT_FAILURE;
        }
        // создаем ообработчика
        pid_t worker = fork();
        if (worker == 0) {
            close(server_fd);
            handle_client(client);
            close(client);
            // завершаем дочерний процесс
            _exit(EXIT_SUCCESS);
        }
        if (worker < 0)
            log_error("fork client");
        close(client);
    }
}
