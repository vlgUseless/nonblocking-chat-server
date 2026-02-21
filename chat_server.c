#define _XOPEN_SOURCE 700 // X/Open Issue 7 (POSIX.1-2008 + XSI-расширения)
#define _DEFAULT_SOURCE   // GNU/bsd фичи

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <syslog.h>
#include <time.h>
#include <limits.h>
#include <stdbool.h>
#include <signal.h>
#include <ctype.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>

// Путь к лог-файлу можно переопределить при сборке: -DLOG_FILE=\"/path/to/log\"
#ifndef LOG_FILE
#define LOG_FILE "/tmp/chat_server.log"
#endif

#define SERVER_PORT 5555

// Немного ANSI-цветов для красоты (в nc/telnet будет видно в нормальном терминале)
#define ANSI_RESET   "\033[0m"
#define ANSI_BOLD    "\033[1m"
#define ANSI_GREEN   "\033[32m"
#define ANSI_CYAN    "\033[36m"
#define ANSI_MAGENTA "\033[35m"
#define ANSI_YELLOW  "\033[33m"

static FILE *logf = NULL;
static volatile sig_atomic_t stop = 0;

struct client {
    int fd;
    char name[32];      // ник; пустая строка, если ещё не установлен
    char addr_str[INET_ADDRSTRLEN]; // строка с IP (например, "127.0.0.1")
    uint16_t port;      // удалённый порт
    char inbuf[4096];   // приёмный буфер
    size_t in_len;      // сколько байт уже в inbuf
    bool want_quit;     // пометили /quit, нужно закрыть соединение
};


#define MAX_MSG_RECIPIENTS 16
#define MAX_CLIENTS FD_SETSIZE
static struct client clients[MAX_CLIENTS];
static size_t nclients = 0;

// ---------- Логирование ----------

static void log_msg(int priority, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);

    char msg[1024];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);

    if (logf) {
        fprintf(logf, "[%02d-%02d-%04d %02d:%02d:%02d] %s\n",
                tm.tm_mday, tm.tm_mon + 1, tm.tm_year + 1900,
                tm.tm_hour, tm.tm_min, tm.tm_sec,
                msg);
        fflush(logf);
    }

    syslog(priority, "%s", msg);
}

static void send_best_effort(int fd, const char *buf, size_t len, const char *tag) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n == 0) {
            log_msg(LOG_WARNING, "%s to fd=%d returned 0 bytes", tag, fd);
            return;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            log_msg(LOG_WARNING, "%s to fd=%d would block, dropped %zu bytes",
                    tag, fd, len - off);
            return;
        }
        log_msg(LOG_WARNING, "%s to fd=%d failed: %s", tag, fd, strerror(errno));
        return;
    }
}

static void handle_sigterm(int sig) {
    (void)sig;
    stop = 1;
}

// Найти клиента по нику
static struct client *find_by_name(const char *name) {
    for (size_t i = 0; i < nclients; i++) {
        if (strcmp(clients[i].name, name) == 0)
            return &clients[i];
    }
    return NULL;
}

// Широковещательные "системные" сообщения (join/leave и т.п.)
static void broadcast_system(const char *text) {
    char buf[512];
    int w = snprintf(
        buf, sizeof(buf),
        ANSI_CYAN "*** %s ***" ANSI_RESET "\n",
        text
    );
    if (w <= 0)
        return;
    size_t len = (w >= (int)sizeof(buf)) ? (sizeof(buf) - 1) : (size_t)w;

    for (size_t i = 0; i < nclients; i++) {
        send_best_effort(clients[i].fd, buf, len, "system broadcast");
    }
}

// Удалить клиента по индексу и оповестить остальных
static void remove_client(size_t i) {
    // Сохраняем имя до того, как структура будет перезаписана
    char name[32];
    bool had_name = (clients[i].name[0] != '\0');
    if (had_name) {
        strncpy(name, clients[i].name, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
    }

    int fd = clients[i].fd;
    log_msg(LOG_INFO, "Removing client fd=%d", fd);

    shutdown(fd, SHUT_RDWR);
    close(fd);

    if (i != nclients - 1) {
        clients[i] = clients[nclients - 1];
    }
    nclients--;

    // После удаления можно разослать системное сообщение
    char msg[128];
    if (had_name) {
        snprintf(msg, sizeof(msg),
                 "%s left the chat. Online: %zu",
                 name, nclients);
    } else {
        snprintf(msg, sizeof(msg),
                 "A user left the chat. Online: %zu",
                 nclients);
    }
    if (nclients > 0) {           // если ещё кто-то остался
        broadcast_system(msg);
    }
}


// Отправка строки одному клиенту
static void send_to_client(struct client *cl, const char *msg) {
    size_t len = strlen(msg);
    if (len == 0)
        return;

    send_best_effort(cl->fd, msg, len, "send");
    // Очередь исходящих сообщений не реализована:
    // если сокет не готов к записи, хвост сообщения отбрасывается.
}

// Широковещательная рассылка обычных сообщений
static void broadcast_from(struct client *from, const char *text) {
    char buf[4096];

    char name_buf[64];
    const char *name;
    if (from->name[0]) {
        name = from->name;
    } else {
        // аноним: добавляем адрес
        snprintf(name_buf, sizeof(name_buf),
                 "anonymous(%s:%u)",
                 from->addr_str, (unsigned)from->port);
        name = name_buf;
    }

    int written = snprintf(
        buf, sizeof(buf),
        ANSI_GREEN "[%s]" ANSI_RESET " %s\n",
        name, text
    );
    if (written <= 0)
        return;
    size_t len = (written >= (int)sizeof(buf))
                     ? (sizeof(buf) - 1)
                     : (size_t)written;

    for (size_t i = 0; i < nclients; i++) {
        struct client *cl = &clients[i];
        if (cl == from)
            continue;
        send_best_effort(cl->fd, buf, len, "broadcast");
    }
}

// ---------- Демонизация ----------
static int daemonize(void) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid > 0) exit(EXIT_SUCCESS); // Родитель уходит

    if (setsid() < 0) return -1;

    pid = fork();
    if (pid < 0) return -1;
    if (pid > 0) exit(EXIT_SUCCESS);

    umask(0);
    if (chdir("/") != 0) return -1;

    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    int fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        dup2(fd, STDIN_FILENO);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > 2) close(fd);
    }
    return 0;
}

// ---------- Разбор одной строки от клиента ----------

// Поддерживаем команды:
//   NICK <имя>          — установить ник (уникальный)
//   /msg <n1[,n2,...]> <text> — личное сообщение одному или нескольким
//   /quit               — выйти из чата (закрыть соединение)
//   <любой текст>       — широковещательно всем остальным
static void handle_client_line(struct client *cl, const char *line_in) {
    // 0) Скопируем входную строку в локальный буфер с ограничением длины
    unsigned char raw[512];
    size_t len = strnlen(line_in, sizeof(raw) - 1);
    memcpy(raw, line_in, len);
    raw[len] = '\0';

    // 1) Удаляем по всей строке "явно мусорные" байты:
    //    - управляющие (< 0x20), кроме пробела и таба
    //    - DEL (0x7F)
    //    - 0xFF (часто встречается как спец-байт в протоколах)
    size_t w = 0;
    for (size_t r = 0; r < len; r++) {
        unsigned char c = raw[r];

        if (c < 0x20 && c != ' ' && c != '\t') continue;
        if (c == 0x7F || c == 0xFF) continue;

        raw[w++] = c;
    }
    raw[w] = '\0';
    len = w;

    // 2) Тримим пробелы/табы в начале и в конце
    size_t start = 0;
    while (start < len && (raw[start] == ' ' || raw[start] == '\t')) {
        start++;
    }
    while (len > start &&
           (raw[len - 1] == ' ' || raw[len - 1] == '\t')) {
        len--;
    }
    raw[len] = '\0';

    if (len <= start) {
        return; // строка пустая или целиком из мусора/пробелов
    }

    char *buf = (char *)(raw + start);

    // 3) /quit — клиент хочет отключиться
    if (strcmp(buf, "/quit") == 0 || strcmp(buf, "/exit") == 0) {
        send_to_client(cl, ANSI_YELLOW "Bye! Closing connection...\n" ANSI_RESET);
        cl->want_quit = true;
        return;
    }

    // 4) NICK <имя> (ник должен быть уникален, различаем первое присвоение и переименование)
    if (strncmp(buf, "NICK ", 5) == 0) {
        const char *nick = buf + 5;
        while (*nick == ' ' || *nick == '\t') nick++;
        if (*nick == '\0') {
            send_to_client(cl, ANSI_YELLOW "Usage: NICK <name>\n" ANSI_RESET);
            return;
        }

        // проверяем, что ник не занят другим клиентом
        struct client *other = find_by_name(nick);
        if (other && other != cl) {
            send_to_client(cl,
                           ANSI_YELLOW "[server] Nick already in use\n" ANSI_RESET);
            return;
        }

        bool had_name = (cl->name[0] != '\0');
        char old_name[sizeof(cl->name)];
        if (had_name) {
            strncpy(old_name, cl->name, sizeof(old_name) - 1);
            old_name[sizeof(old_name) - 1] = '\0';
        }

        // можно ставить
        strncpy(cl->name, nick, sizeof(cl->name) - 1);
        cl->name[sizeof(cl->name) - 1] = '\0';

        char msg[128];
        snprintf(msg, sizeof(msg), "Your nick is now '%s'", cl->name);
        send_to_client(cl, ANSI_CYAN "[server] " ANSI_RESET);
        send_to_client(cl, msg);
        send_to_client(cl, "\n");

        // системное сообщение
        char sysmsg[128] = {0};
        if (!had_name) {
            // первое появление: показываем онлайн
            snprintf(sysmsg, sizeof(sysmsg),
                    "%s joined the chat. Online: %zu",
                    cl->name, nclients);
        } else if (strcmp(old_name, cl->name) != 0) {
            // переименование: можно (но не обязательно) показывать онлайн
            snprintf(sysmsg, sizeof(sysmsg),
                    "%s is now known as %s. Online: %zu",
                    old_name, cl->name, nclients);
        }
        if (sysmsg[0] != '\0') {
            broadcast_system(sysmsg);
        }

        log_msg(LOG_INFO, "Client fd=%d set nick to '%s'", cl->fd, cl->name);
        return;
    }

    // 5) /msg <n1[,n2,...]> <text>
    //    Поддерживаем несколько получателей через запятую
    if (strncmp(buf, "/msg", 4) == 0 &&
        (buf[4] == '\0' || buf[4] == ' ' || buf[4] == '\t')) {
        const unsigned char *p = (const unsigned char *)buf + 4;

        // пропускаем пробелы/табы и "странные" байты между "/msg" и списком ников
        while (*p &&
               (*p == ' ' || *p == '\t' ||
                *p < 0x20 || *p == 0x7F || *p == 0xFF)) {
            p++;
        }
        if (*p == '\0') {
            send_to_client(cl,
                           ANSI_YELLOW "Usage: /msg <n1[,n2,...]> <text>\n" ANSI_RESET);
            return;
        }

        // Разбираем список ников вида nick1,nick2,nick3
        char recipients[MAX_MSG_RECIPIENTS][32];
        size_t nrecips = 0;

        while (*p && nrecips < MAX_MSG_RECIPIENTS) {
            // пропустим случайные пробелы перед ником
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '\0') break;

            const unsigned char *nick_start = p;
            while (*p && *p != ',' && *p != ' ' && *p != '\t') {
                p++;
            }
            size_t nick_len = (size_t)(p - nick_start);
            if (nick_len == 0) {
                // пустой ник (типа ",,") — считаем ошибкой
                send_to_client(cl,
                               ANSI_YELLOW "Usage: /msg <n1[,n2,...]> <text>\n" ANSI_RESET);
                return;
            }

            // копируем ник с обрезкой по размеру буфера
            if (nick_len >= sizeof(recipients[0])) {
                nick_len = sizeof(recipients[0]) - 1;
            }
            memcpy(recipients[nrecips], nick_start, nick_len);
            recipients[nrecips][nick_len] = '\0';

            // пропускаем пробелы после ника
            while (*p == ' ' || *p == '\t') p++;

            if (*p == ',') {
                p++;        // ещё один ник
                nrecips++;
                continue;
            }

            // если не запятая — значит, список ников закончился
            nrecips++;
            break;
        }

        if (nrecips == 0) {
            send_to_client(cl,
                           ANSI_YELLOW "Usage: /msg <n1[,n2,...]> <text>\n" ANSI_RESET);
            return;
        }

        // теперь p указывает на пробелы перед текстом или на сам текст
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') {
            send_to_client(cl,
                           ANSI_YELLOW "Usage: /msg <n1[,n2,...]> <text>\n" ANSI_RESET);
            return;
        }

        // Проверяем, что все ники существуют, и собираем УНИКАЛЬНЫХ получателей
        struct client *dsts[MAX_MSG_RECIPIENTS];
        size_t ndsts = 0;

        for (size_t i = 0; i < nrecips; i++) {
            struct client *dst = find_by_name(recipients[i]);
            if (!dst) {
                char msg[128];
                snprintf(msg, sizeof(msg),
                         ANSI_YELLOW "[server] No such user: %s\n" ANSI_RESET,
                         recipients[i]);
                send_to_client(cl, msg);
                return; // при первой же ошибке — ничего не отправляем
            }

            // защита от дубликатов в списке: сравниваем по указателю
            bool dup = false;
            for (size_t j = 0; j < ndsts; j++) {
                if (dsts[j] == dst) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }

            dsts[ndsts++] = dst;
        }

        if (ndsts == 0) {
            // на всякий случай, но сюда по логике не попадём
            send_to_client(cl,
                           ANSI_YELLOW "[server] No valid recipients\n" ANSI_RESET);
            return;
        }

        // Формируем итоговое сообщение
        char out[512];
        char from_buf[64];
        const char *from_name;

        if (cl->name[0]) {
            from_name = cl->name;
        } else {
            snprintf(from_buf, sizeof(from_buf),
                     "anonymous(%s:%u)",
                     cl->addr_str, (unsigned)cl->port);
            from_name = from_buf;
        }

        snprintf(out, sizeof(out),
                 ANSI_MAGENTA "[PM from %s]" ANSI_RESET " %s\n",
                 from_name, (const char *)p);

        // Отправляем всем уникальным получателям
        for (size_t i = 0; i < ndsts; i++) {
            send_to_client(dsts[i], out);
        }

        return;
    }
    
    // 6) всё остальное — широковещание (тут используем buf целиком, с русским и т.п.)
    broadcast_from(cl, buf);
}


// ---------- main ----------
int main(void) {
    openlog("chat_server", LOG_PID | LOG_NDELAY, LOG_DAEMON);

    if (daemonize() != 0) {
        log_msg(LOG_ERR, "daemonize failed: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    logf = fopen(LOG_FILE, "a");
    if (!logf) {
        log_msg(LOG_ERR, "cannot open log file: %s", strerror(errno));
        // продолжаем работать, пишем только в syslog
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigterm;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) < 0) {
        log_msg(LOG_ERR, "sigaction(SIGTERM) failed: %s", strerror(errno));
    }
    if (sigaction(SIGINT, &sa, NULL) < 0) {
        log_msg(LOG_ERR, "sigaction(SIGINT) failed: %s", strerror(errno));
    }

    struct sigaction sa_ignore;
    memset(&sa_ignore, 0, sizeof(sa_ignore));
    sa_ignore.sa_handler = SIG_IGN;
    sigemptyset(&sa_ignore.sa_mask);
    if (sigaction(SIGPIPE, &sa_ignore, NULL) < 0) {
        log_msg(LOG_ERR, "sigaction(SIGPIPE) failed: %s", strerror(errno));
    }

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        log_msg(LOG_ERR, "socket error: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    // Быстрое переиспользование сокета
    int opt = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        log_msg(LOG_WARNING, "setsockopt(SO_REUSEADDR) failed: %s", strerror(errno));
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(listener, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        log_msg(LOG_ERR, "bind error: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    if (listen(listener, 10) < 0) {
        log_msg(LOG_ERR, "listen error: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    int flags = fcntl(listener, F_GETFL, 0);
    if (flags < 0 || fcntl(listener, F_SETFL, flags | O_NONBLOCK) < 0) {
        log_msg(LOG_ERR, "fcntl O_NONBLOCK failed: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    log_msg(LOG_INFO, "Server started on port %d", SERVER_PORT);

    while (!stop) {
        fd_set readfds;
        FD_ZERO(&readfds);

        FD_SET(listener, &readfds);
        int max_fd = listener;

        for (size_t i = 0; i < nclients; i++) {
            FD_SET(clients[i].fd, &readfds);
            if (clients[i].fd > max_fd) max_fd = clients[i].fd;
        }

        int rv = select(max_fd + 1, &readfds, NULL, NULL, NULL);
        if (rv < 0) {
            if (errno == EINTR) continue;
            log_msg(LOG_ERR, "select error: %s", strerror(errno));
            break;
        }

        // 1) Новые подключения
        if (FD_ISSET(listener, &readfds)) {
            while (1) {
                struct sockaddr_in cliaddr;
                socklen_t clilen = sizeof(cliaddr);
                int client_fd = accept(listener,
                                    (struct sockaddr *)&cliaddr,
                                    &clilen);
                if (client_fd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break; // новых клиентов нет
                    }
                    if (errno == EINTR) continue;
                    log_msg(LOG_ERR, "accept error: %s", strerror(errno));
                    break;
                }

                int cflags = fcntl(client_fd, F_GETFL, 0);
                if (cflags < 0 ||
                    fcntl(client_fd, F_SETFL, cflags | O_NONBLOCK) < 0) {
                    log_msg(LOG_ERR,
                            "fcntl(O_NONBLOCK) for client failed: %s",
                            strerror(errno));
                    close(client_fd);
                    continue;
                }

                if (nclients >= MAX_CLIENTS) {
                    log_msg(LOG_WARNING, "Too many clients, rejecting");
                    close(client_fd);
                    continue;
                }
                if (client_fd >= FD_SETSIZE) {
                    log_msg(LOG_WARNING, "client fd=%d exceeds FD_SETSIZE=%d, rejecting",
                            client_fd, FD_SETSIZE);
                    close(client_fd);
                    continue;
                }

                struct client *newcl = &clients[nclients];
                newcl->fd = client_fd;
                newcl->name[0] = '\0';
                newcl->in_len = 0;
                newcl->want_quit = false;

                // сохраняем IP и порт
                if (!inet_ntop(AF_INET, &cliaddr.sin_addr,
                            newcl->addr_str, sizeof(newcl->addr_str))) {
                    // на всякий случай, если вдруг не получилось
                    strncpy(newcl->addr_str, "unknown", sizeof(newcl->addr_str) - 1);
                    newcl->addr_str[sizeof(newcl->addr_str) - 1] = '\0';
                }
                newcl->port = ntohs(cliaddr.sin_port);

                nclients++;

                log_msg(LOG_INFO, "New client fd=%d, addr=%s:%u",
                        client_fd, newcl->addr_str, (unsigned)newcl->port);

                const char *hello =
                    ANSI_CYAN
                    "========================================\n"
                    "  Simple Chat Server (lab5)\n"
                    "========================================\n"
                    "Команды:\n"
                    "  NICK <name>               — установить ник\n"
                    "  /msg <n1[,n2,...]> <text> — личное сообщение\n"
                    "одному или нескольким\n"
                    "  /quit                     — выход из чата\n"
                    "Просто напишите строку и Enter — сообщение\n"
                    "уйдёт всем участникам.\n"
                    "========================================\n"
                    ANSI_RESET;
                send_best_effort(client_fd, hello, strlen(hello), "hello");
            }
        }


        // 2) Данные от существующих клиентов
        for (size_t i = 0; i < nclients; ) {
            struct client *cl = &clients[i];
            int fd = cl->fd;

            if (!FD_ISSET(fd, &readfds)) {
                i++;
                continue;
            }

            char buf[1024];
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n > 0) {
                if (cl->in_len + (size_t)n > sizeof(cl->inbuf)) {
                    log_msg(LOG_WARNING,
                            "Input buffer overflow from fd=%d, dropping", fd);
                    cl->in_len = 0; // сброс
                } else {
                    memcpy(cl->inbuf + cl->in_len, buf, (size_t)n);
                    cl->in_len += (size_t)n;

                    // разбираем строки по '\n'
                    size_t start = 0;
                    for (size_t j = 0; j < cl->in_len; j++) {
                        if (cl->inbuf[j] == '\n') {
                            size_t linelen = j - start;
                            if (linelen > 0 &&
                                cl->inbuf[start + linelen - 1] == '\r') {
                                linelen--;
                            }
                            char line[4096];
                            if (linelen >= sizeof(line)) {
                                linelen = sizeof(line) - 1;
                            }
                            memcpy(line, cl->inbuf + start, linelen);
                            line[linelen] = '\0';

                            handle_client_line(cl, line);
                            start = j + 1;
                        }
                    }

                    if (start > 0) {
                        size_t remaining = cl->in_len - start;
                        memmove(cl->inbuf, cl->inbuf + start, remaining);
                        cl->in_len = remaining;
                    }
                }

                if (cl->want_quit) {
                    log_msg(LOG_INFO, "Client fd=%d requested quit", fd);
                    remove_client(i); // i не увеличиваем, сюда переехал последний
                } else {
                    i++;
                }
            } else if (n == 0) {
                log_msg(LOG_INFO, "Client fd=%d disconnected", fd);
                remove_client(i); // на место i переехал последний клиент
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    i++; // сейчас нечего читать
                } else {
                    log_msg(LOG_ERR,
                            "recv error on fd=%d: %s", fd, strerror(errno));
                    remove_client(i);
                }
            }
        }
    }

    log_msg(LOG_INFO, "Shutting down");
    close(listener);
    for (size_t i = 0; i < nclients; i++) {
        close(clients[i].fd);
    }
    if (logf) {
        fclose(logf);
        logf = NULL;
    }
    closelog();

    return EXIT_SUCCESS;
}
