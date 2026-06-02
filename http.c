/*
 * http.c — minimal HTTP/1.1 static-file server
 * Corg-Labs educational networking demo
 *
 * Build:  gcc http.c -o http
 * Usage:  ./http              # port 8080, current directory
 *         ./http 9090 /var/www
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ── constants ────────────────────────────────────────────────── */
#define DEFAULT_PORT    8080
#define DEFAULT_ROOT    "."
#define BACKLOG         64
#define REQUEST_MAX     8192
#define SEND_BUF        65536

/* ── MIME types ───────────────────────────────────────────────── */
typedef struct { const char *ext; const char *mime; } mime_entry_t;
static const mime_entry_t MIME_TABLE[] = {
    { "html", "text/html; charset=utf-8"   },
    { "htm",  "text/html; charset=utf-8"   },
    { "css",  "text/css"                   },
    { "js",   "application/javascript"     },
    { "json", "application/json"           },
    { "png",  "image/png"                  },
    { "jpg",  "image/jpeg"                 },
    { "jpeg", "image/jpeg"                 },
    { "gif",  "image/gif"                  },
    { "svg",  "image/svg+xml"              },
    { "ico",  "image/x-icon"               },
    { "txt",  "text/plain"                 },
    { "pdf",  "application/pdf"            },
    { "wasm", "application/wasm"           },
    { NULL,   "application/octet-stream"   },
};

static const char *mime_for(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return MIME_TABLE[14].mime;
    dot++;
    for (int i = 0; MIME_TABLE[i].ext; i++)
        if (strcasecmp(MIME_TABLE[i].ext, dot) == 0)
            return MIME_TABLE[i].mime;
    return MIME_TABLE[14].mime;
}

/* ── RFC 1123 date ────────────────────────────────────────────── */
static void http_date(char *buf, size_t n) {
    time_t now = time(NULL);
    struct tm *gmt = gmtime(&now);
    strftime(buf, n, "%a, %d %b %Y %H:%M:%S GMT", gmt);
}

/* ── send full buffer ─────────────────────────────────────────── */
static int send_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) return -1;
        p += n; len -= n;
    }
    return 0;
}

/* ── send an HTTP error ───────────────────────────────────────── */
static void send_error(int fd, int code, const char *reason) {
    char date[64]; http_date(date, sizeof(date));
    char body[256];
    int blen = snprintf(body, sizeof(body),
        "<html><body><h1>%d %s</h1></body></html>\r\n", code, reason);
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Date: %s\r\n"
        "Content-Type: text/html\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n",
        code, reason, date, blen);
    send_all(fd, hdr, hlen);
    send_all(fd, body, blen);
}

/* ── handle one HTTP connection ──────────────────────────────── */
static void handle_client(int cfd, const char *root, const char *client_ip) {
    /* Read request */
    char req[REQUEST_MAX + 1];
    int total = 0;
    while (total < REQUEST_MAX) {
        ssize_t n = read(cfd, req + total, REQUEST_MAX - total);
        if (n <= 0) break;
        total += n;
        req[total] = '\0';
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) break;
    }
    req[total] = '\0';

    /* Parse request line */
    char method[16], raw_path[1024], proto[16];
    if (sscanf(req, "%15s %1023s %15s", method, raw_path, proto) != 3) {
        send_error(cfd, 400, "Bad Request");
        return;
    }

    /* Only handle GET (and HEAD for completeness) */
    int is_head = (strcmp(method, "HEAD") == 0);
    if (strcmp(method, "GET") != 0 && !is_head) {
        send_error(cfd, 405, "Method Not Allowed");
        return;
    }

    /* Strip query string */
    char *qs = strchr(raw_path, '?');
    if (qs) *qs = '\0';

    /* Decode %xx */
    char decoded[1024];
    int di = 0;
    for (int i = 0; raw_path[i] && di < (int)sizeof(decoded) - 1; i++) {
        if (raw_path[i] == '%' && raw_path[i+1] && raw_path[i+2]) {
            char hex[3] = { raw_path[i+1], raw_path[i+2], 0 };
            decoded[di++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            decoded[di++] = raw_path[i];
        }
    }
    decoded[di] = '\0';

    /* Prevent directory traversal */
    if (strstr(decoded, "..")) {
        send_error(cfd, 403, "Forbidden");
        return;
    }

    /* Build filesystem path */
    char fspath[2048];
    snprintf(fspath, sizeof(fspath), "%s%s", root, decoded);

    /* If path ends with '/' serve index.html */
    size_t fslen = strlen(fspath);
    if (fspath[fslen - 1] == '/')
        strncat(fspath, "index.html", sizeof(fspath) - fslen - 1);

    /* Stat the file */
    struct stat st;
    if (stat(fspath, &st) != 0) {
        send_error(cfd, 404, "Not Found");
        printf("  [%s] GET %s 404\n", client_ip, decoded);
        return;
    }
    if (!S_ISREG(st.st_mode)) {
        send_error(cfd, 403, "Forbidden");
        printf("  [%s] GET %s 403\n", client_ip, decoded);
        return;
    }

    /* Open file */
    int ffd = open(fspath, O_RDONLY);
    if (ffd < 0) {
        send_error(cfd, 403, "Forbidden");
        return;
    }

    /* Timing */
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    /* Send headers */
    char date[64]; http_date(date, sizeof(date));
    const char *mime = mime_for(fspath);
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Date: %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lld\r\n"
        "Connection: close\r\n\r\n",
        date, mime, (long long)st.st_size);
    send_all(cfd, hdr, hlen);

    /* Send body */
    long long sent = 0;
    if (!is_head) {
        char buf[SEND_BUF];
        ssize_t n;
        while ((n = read(ffd, buf, sizeof(buf))) > 0) {
            send_all(cfd, buf, n);
            sent += n;
        }
    }
    close(ffd);

    gettimeofday(&t1, NULL);
    double ms = (t1.tv_sec - t0.tv_sec) * 1000.0
              + (t1.tv_usec - t0.tv_usec) / 1000.0;

    printf("  [%s] GET %s 200  %lld bytes  %.2fms\n",
           client_ip, decoded, (long long)st.st_size, ms);
}

/* ── reap zombies ─────────────────────────────────────────────── */
static void sigchld_handler(int s) {
    (void)s;
    while (waitpid(-1, NULL, WNOHANG) > 0);
}

/* ── main ─────────────────────────────────────────────────────── */
int main(int argc, char *argv[]) {
    int port = DEFAULT_PORT;
    const char *root = DEFAULT_ROOT;

    if (argc >= 2) port = atoi(argv[1]);
    if (argc >= 3) root = argv[2];
    if (port <= 0 || port > 65535) { fprintf(stderr, "Invalid port\n"); return 1; }

    /* Ignore SIGPIPE — don't crash on broken connections */
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, sigchld_handler);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }

    int yes = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons((uint16_t)port),
        .sin_addr.s_addr = INADDR_ANY,
    };
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(lfd, BACKLOG) < 0) { perror("listen"); return 1; }

    printf("Corg-Labs HTTP server\n");
    printf("Serving  : %s\n", root);
    printf("Listening: http://0.0.0.0:%d/\n\n", port);

    for (;;) {
        struct sockaddr_in cli;
        socklen_t clilen = sizeof(cli);
        int cfd = accept(lfd, (struct sockaddr *)&cli, &clilen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }

        char client_ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &cli.sin_addr, client_ip, sizeof(client_ip));

        pid_t pid = fork();
        if (pid < 0) { perror("fork"); close(cfd); continue; }
        if (pid == 0) {
            close(lfd);
            handle_client(cfd, root, client_ip);
            close(cfd);
            exit(0);
        }
        close(cfd);
    }
    close(lfd);
    return 0;
}
