/* realpath()/PATH_MAX need the POSIX.1-2008 feature set under -std=c17. */
#define _XOPEN_SOURCE 700

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <signal.h>
#include <openssl/ssl.h>
#include <time.h>
#include <openssl/err.h>

#define SERVER_PORT 8080
#define THREAD_POOL_SIZE 4
#define QUEUE_SIZE 64

int queue[QUEUE_SIZE];
int queue_head = 0;
int queue_tail = 0;
int queue_count = 0;

pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  queue_not_empty = PTHREAD_COND_INITIALIZER;
pthread_cond_t  queue_not_full  = PTHREAD_COND_INITIALIZER;
SSL_CTX *ssl_ctx = NULL;



SSL_CTX *create_ssl_context(void) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == NULL) {
        ERR_print_errors_fp(stderr);
        return NULL;
    }
    if (SSL_CTX_use_certificate_file(ctx, "cert.pem", SSL_FILETYPE_PEM) <= 0 ||
        SSL_CTX_use_PrivateKey_file(ctx, "key.pem", SSL_FILETYPE_PEM) <= 0) {
        ERR_print_errors_fp(stderr);
        SSL_CTX_free(ctx);
        return NULL;
    }
    return ctx;
}


void enqueue(int client_socket) {
    pthread_mutex_lock(&queue_mutex);
    while (queue_count == QUEUE_SIZE) {
        pthread_cond_wait(&queue_not_full, &queue_mutex);
    }
    queue[queue_tail] = client_socket;
    queue_tail = (queue_tail + 1) % QUEUE_SIZE;
    queue_count++;
    pthread_cond_signal(&queue_not_empty);
    pthread_mutex_unlock(&queue_mutex);
}

int dequeue(void) {
    pthread_mutex_lock(&queue_mutex);
    while (queue_count == 0) {
        pthread_cond_wait(&queue_not_empty, &queue_mutex);
    }
    int client_socket = queue[queue_head];
    queue_head = (queue_head + 1) % QUEUE_SIZE;
    queue_count--;
    pthread_cond_signal(&queue_not_full);
    pthread_mutex_unlock(&queue_mutex);
    return client_socket;
}

const char *get_content_type(const char *path) {
    const char *ext = strrchr(path, '.');
    if (ext == NULL) return "application/octet-stream";
    if (strcmp(ext, ".html") == 0) return "text/html";
    if (strcmp(ext, ".css") == 0)  return "text/css";
    if (strcmp(ext, ".js") == 0)   return "application/javascript";
    if (strcmp(ext, ".json") == 0) return "application/json";
    if (strcmp(ext, ".png") == 0)  return "image/png";
    if (strcmp(ext, ".svg") == 0)   return "image/svg+xml";
    if (strcmp(ext, ".ico") == 0)   return "image/x-icon";
    if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0) return "image/jpeg";
    if (strcmp(ext, ".webp") == 0)  return "image/webp";
    if (strcmp(ext, ".woff2") == 0) return "font/woff2";
    return "application/octet-stream";
}

/* ------------------------------------------------------------------------- */
/* Request path handling                                                      */
/* ------------------------------------------------------------------------- */

#define DOCROOT      "./public"
#define MAX_URL_PATH 512
#define DEFAULT_PAGE "index.html"

typedef enum {
    PATH_OK = 0,
    PATH_BAD_REQUEST,
    PATH_FORBIDDEN,
    PATH_NOT_FOUND
} path_status;

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decode src into dst. Rejects malformed escapes and control bytes. */
static int url_decode(const char *src, char *dst, size_t dst_size)
{
    size_t out = 0;

    for (size_t i = 0; src[i] != '\0'; i++) {
        char c = src[i];

        if (c == '%') {
            int hi = hex_value(src[i + 1]);
            int lo = (hi < 0) ? -1 : hex_value(src[i + 2]);
            if (hi < 0 || lo < 0) return -1;
            c = (char)((hi << 4) | lo);
            i += 2;
        }

        /* NUL, control characters and backslashes do not belong in a URL path. */
        if (c == '\0' || (unsigned char)c < 0x20 || c == 0x7f || c == '\\') {
            return -1;
        }
        if (out + 1 >= dst_size) return -1;
        dst[out++] = c;
    }

    dst[out] = '\0';
    return 0;
}

/* Cached canonical docroot, resolved once so it does not depend on the CWD. */
static char docroot_real[PATH_MAX];
static pthread_once_t docroot_once = PTHREAD_ONCE_INIT;

static void init_docroot(void)
{
    if (realpath(DOCROOT, docroot_real) == NULL) {
        docroot_real[0] = '\0';
        perror("realpath " DOCROOT);
    }
}

static int has_extension(const char *rel)
{
    const char *last_slash = strrchr(rel, '/');
    const char *base = (last_slash != NULL) ? last_slash + 1 : rel;
    return strchr(base, '.') != NULL;
}

/*
 * Map an absolute URL path to a regular file inside DOCROOT.
 * The URL is decoded, the query string dropped and the result canonicalized;
 * anything that escapes the docroot after resolution is rejected.
 */
static path_status resolve_request_path(const char *url_path, char *out, size_t out_size)
{
    char raw[MAX_URL_PATH];
    char decoded[MAX_URL_PATH];
    char candidate[PATH_MAX];
    char resolved[PATH_MAX];

    /* Split off the query string / fragment before decoding, so %3f stays literal. */
    size_t raw_len = strcspn(url_path, "?#");
    if (raw_len == 0 || raw_len >= sizeof(raw)) return PATH_BAD_REQUEST;

    memcpy(raw, url_path, raw_len);
    raw[raw_len] = '\0';

    if (url_decode(raw, decoded, sizeof(decoded)) != 0) return PATH_BAD_REQUEST;
    if (decoded[0] != '/') return PATH_BAD_REQUEST;

    const char *rel = decoded + 1;
    char rel_buf[PATH_MAX];
    const char *tail;
    if (*rel == '\0') {
        tail = DEFAULT_PAGE;
    } else if (decoded[strlen(decoded) - 1] == '/') {
        int m = snprintf(rel_buf, sizeof(rel_buf), "%s%s", rel, DEFAULT_PAGE);
        if (m < 0 || (size_t)m >= sizeof(rel_buf)) return PATH_BAD_REQUEST;
        tail = rel_buf;
    } else {
        tail = rel;
    }

    int n = snprintf(candidate, sizeof(candidate), "%s/%s%s",
                     DOCROOT, tail, has_extension(tail) ? "" : ".html");
    if (n < 0 || (size_t)n >= sizeof(candidate)) return PATH_BAD_REQUEST;

    pthread_once(&docroot_once, init_docroot);
    if (docroot_real[0] == '\0') return PATH_NOT_FOUND;

    if (realpath(candidate, resolved) == NULL) return PATH_NOT_FOUND;

    /* The canonical path must live inside the canonical docroot. */
    size_t root_len = strlen(docroot_real);
    if (strncmp(resolved, docroot_real, root_len) != 0 ||
        (resolved[root_len] != '\0' && resolved[root_len] != '/')) {
        return PATH_FORBIDDEN;
    }

    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) return PATH_NOT_FOUND;

    n = snprintf(out, out_size, "%s", resolved);
    if (n < 0 || (size_t)n >= out_size) return PATH_BAD_REQUEST;
    return PATH_OK;
}

/* ------------------------------------------------------------------------- */
/* Responses                                                                  */
/* ------------------------------------------------------------------------- */


/* SSL_write may accept only part of the buffer, so keep writing. */
static int ssl_send_all(SSL *ssl, const void *data, size_t len)
{
    const char *p = data;

    while (len > 0) {
        int written = SSL_write(ssl, p, (int)len);
        if (written > 0) {
            p += written;
            len -= (size_t)written;
        } else {
            int err = SSL_get_error(ssl, written);
            if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                continue;
            }
            ERR_print_errors_fp(stderr);
            return -1;
        }
    }
    return 0;
}
/* Read until end of HTTP headers ("\r\n\r\n") or buffer capacity is reached.
 * Returns:
 *   1  -> full headers read
 *   0  -> EOF before "\r\n\r\n"
 *  -1  -> SSL error
 *  -2  -> headers exceeded buffer size (431 / 400)
 */
static int read_http_headers(SSL *ssl, char *buf, size_t buf_size, size_t *out_len)
{
    size_t total = 0;
    *out_len = 0;

    while (total + 1 < buf_size) {
        int n = SSL_read(ssl, buf + total, (int)(buf_size - 1 - total));
        if (n > 0) {
            total += (size_t)n;
            buf[total] = '\0';

            if (strstr(buf, "\r\n\r\n") != NULL) {
                *out_len = total;
                return 1;
            }
        } else {
            int err = SSL_get_error(ssl, n);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                continue;
            }
            if (err == SSL_ERROR_ZERO_RETURN) {
                *out_len = total;
                return 0;
            }
            ERR_print_errors_fp(stderr);
            return -1;
        }
    }

    return -2;
}

static void send_status(SSL *ssl, int code, const char *reason, const char *body)
{
    char header[512];
    size_t body_len = strlen(body);

    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: text/html; charset=utf-8\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     code, reason, body_len);
    if (n < 0 || (size_t)n >= sizeof(header)) return;

    if (ssl_send_all(ssl, header, (size_t)n) == 0) {
        (void)ssl_send_all(ssl, body, body_len);
    }
}

static void serve_file(SSL *ssl, const char *file_path)
{
    FILE *file = fopen(file_path, "rb");
    if (file == NULL) {
        send_status(ssl, 500, "Internal Server Error", "<h1>Internal Server Error</h1>");
        return;
    }

    struct stat st;
    if (fstat(fileno(file), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        fclose(file);
        send_status(ssl, 404, "Not Found", "<h1>Not Found</h1>");
        return;
    }

    char header[512];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %lld\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     get_content_type(file_path), (long long)st.st_size);
    if (n < 0 || (size_t)n >= sizeof(header) || ssl_send_all(ssl, header, (size_t)n) != 0) {
        fclose(file);
        return;
    }

    char body[16384];
    size_t bytes_read;
    while ((bytes_read = fread(body, 1, sizeof(body), file)) > 0) {
        if (ssl_send_all(ssl, body, bytes_read) != 0) break;
    }

    fclose(file);
}

void *worker_thread(void *arg) {
    (void)arg;

   for (;;) {
        int client_socket = dequeue();
        SSL *ssl = SSL_new(ssl_ctx);
        if (ssl == NULL) {
            ERR_print_errors_fp(stderr);
            close(client_socket);
            continue;
        }

        if (SSL_set_fd(ssl, client_socket) <= 0) {
            ERR_print_errors_fp(stderr);
            SSL_free(ssl);
            close(client_socket);
            continue;
        }

        if (SSL_accept(ssl) <= 0) {
            ERR_print_errors_fp(stderr);
        } else {
            char buffer[4096];
            size_t header_len = 0;
            int read_status = read_http_headers(ssl, buffer, sizeof(buffer), &header_len);

            if (read_status == 1 && header_len > 0) {
                char method[16] = {0};
                char path[256] = {0};
                int parsed = sscanf(buffer, "%15s %255s", method, path);
                printf("Method: %s | Path: %s\n", method, path);

                if (parsed < 2 || method[0] == '\0' || path[0] == '\0') {
                    send_status(ssl, 400, "Bad Request", "<h1>Bad Request</h1>");
                } else if (strcmp(method, "GET") != 0) {
                    send_status(ssl, 405, "Method Not Allowed", "<h1>Method Not Allowed</h1>");
                } else {
                    char file_path[PATH_MAX];
                    switch (resolve_request_path(path, file_path, sizeof(file_path))) {
                    case PATH_OK:
                        serve_file(ssl, file_path);
                        break;
                    case PATH_FORBIDDEN:
                        printf("SECURITY: refusing path outside docroot: %s\n", path);
                        send_status(ssl, 403, "Forbidden", "<h1>Forbidden</h1>");
                        break;
                    case PATH_BAD_REQUEST:
                        send_status(ssl, 400, "Bad Request", "<h1>Bad Request</h1>");
                        break;
                    case PATH_NOT_FOUND:
                    default:
                        send_status(ssl, 404, "Not Found", "<h1>Not Found</h1>");
                        break;
                    }
                }
            } else if (read_status == -2) {
                send_status(ssl, 431, "Request Header Fields Too Large",
                            "<h1>Request Header Fields Too Large</h1>");
            }
        }

       if (SSL_shutdown(ssl) < 0) {
            /* Client disconnect during shutdown is common; inspect error if needed. */
            unsigned long e = ERR_peek_error();
            if (e != 0) {
                ERR_print_errors_fp(stderr);
            }
        }
        ERR_clear_error();
        SSL_free(ssl);
        if (close(client_socket) == -1) {
            perror("close client_socket");
        }
    }

    return NULL;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    ssl_ctx = create_ssl_context();
    if (ssl_ctx == NULL) {
        return EXIT_FAILURE;
    }

    int server_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (server_socket == -1) {
        perror("socket");
        SSL_CTX_free(ssl_ctx);
        return EXIT_FAILURE;
    }

    int reuse_addr = 1;
    if (setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(reuse_addr)) == -1) {
        perror("setsockopt SO_REUSEADDR");
        close(server_socket);
        SSL_CTX_free(ssl_ctx);
        return EXIT_FAILURE;
    }

    struct sockaddr_in serverAddr = {0};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(SERVER_PORT);
    serverAddr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(server_socket, (struct sockaddr *)&serverAddr, sizeof(serverAddr)) == -1) {
        perror("bind");
        close(server_socket);
        SSL_CTX_free(ssl_ctx);
        return EXIT_FAILURE;
    }

    if (listen(server_socket, SOMAXCONN) == -1) {
        perror("listen");
        close(server_socket);
        SSL_CTX_free(ssl_ctx);
        return EXIT_FAILURE;
    }

    pthread_t workers[THREAD_POOL_SIZE];
    for (int i = 0; i < THREAD_POOL_SIZE; i++) {
        pthread_create(&workers[i], NULL, worker_thread, NULL);
        pthread_detach(workers[i]);
    }

    printf("HTTPS server listening on port %d (Thread Pool: %d)...\n", SERVER_PORT, THREAD_POOL_SIZE);
    fflush(stdout);

    int exit_status = EXIT_SUCCESS;

    for (;;) {
        struct sockaddr_in client_addr = {0};
        socklen_t client_len = sizeof(client_addr);
        int client_socket = accept(server_socket, (struct sockaddr *)&client_addr, &client_len);

       if (client_socket == -1) {
            if (errno == EINTR || errno == ECONNABORTED) {
                continue;
            }
            if (errno == EMFILE || errno == ENFILE) {
                perror("accept (fd limit)");
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000L }; /* 10 ms */
                nanosleep(&ts, NULL);
                continue;
            }
            perror("accept");
            exit_status = EXIT_FAILURE;
            break;
        }
        char client_ip[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));
        printf("Client connected! IP: %s | FD: %d\n", client_ip, client_socket);
        fflush(stdout);

        enqueue(client_socket);
    }

    if (close(server_socket) == -1) {
        perror("close server_socket");
        exit_status = EXIT_FAILURE;
    }

    SSL_CTX_free(ssl_ctx);
    return exit_status;
}