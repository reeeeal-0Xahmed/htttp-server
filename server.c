#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <signal.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#define SERVER_PORT 8080
#define THREAD_POOL_SIZE 4
#define QUEUE_SIZE 64

int queue[QUEUE_SIZE];
int queue_head = 0;
int queue_tail = 0;
int queue_count = 0;

pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  queue_cond  = PTHREAD_COND_INITIALIZER;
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
    if (queue_count < QUEUE_SIZE) {
        queue[queue_tail] = client_socket;
        queue_tail = (queue_tail + 1) % QUEUE_SIZE;
        queue_count++;
        pthread_cond_signal(&queue_cond);
    } else {
        close(client_socket);
    }
    pthread_mutex_unlock(&queue_mutex);
}

int dequeue(void) {
    pthread_mutex_lock(&queue_mutex);
    while (queue_count == 0) {
        pthread_cond_wait(&queue_cond, &queue_mutex);
    }
    int client_socket = queue[queue_head];
    queue_head = (queue_head + 1) % QUEUE_SIZE;
    queue_count--;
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

void *worker_thread(void *arg) {
    (void)arg;

    for (;;) {
        int client_socket = dequeue();
        SSL *ssl = SSL_new(ssl_ctx);
        SSL_set_fd(ssl, client_socket);

        if (SSL_accept(ssl) <= 0) {
            ERR_print_errors_fp(stderr);
        } else {
            char buffer[4096];
            int bytes_received = SSL_read(ssl, buffer, (int)(sizeof(buffer) - 1));

            if (bytes_received > 0) {
                buffer[bytes_received] = '\0';
                char method[16];
                char path[256];
                sscanf(buffer, "%15s %255s", method, path);
                printf("Method: %s | Path: %s\n", method, path);

                if (strstr(path, "..") != NULL) {
                    printf("SECURITY WARNING: Path traversal attempt: %s\n", path);
                    const char *forbidden =
                        "HTTP/1.1 403 Forbidden\r\n"
                        "Content-Type: text/html\r\n"
                        "Content-Length: 18\r\n"
                        "\r\n"
                        "<h1>Forbidden</h1>";
                    SSL_write(ssl, forbidden, (int)strlen(forbidden));
                } else {
                    char file_path[512];
                    if (strcmp(path, "/") == 0) {
                        snprintf(file_path, sizeof(file_path), "./public/index.html");
                    } else if (strchr(path, '.') == NULL) {
                        snprintf(file_path, sizeof(file_path), "./public%s.html", path);
                    } else {
                        snprintf(file_path, sizeof(file_path), "./public%s", path);
                    }

                    FILE *file = fopen(file_path, "rb");
                     if (file == NULL && strchr(path, '.') == NULL) {
                    snprintf(file_path, sizeof(file_path), "./public/index.html");
                    file = fopen(file_path, "rb");
                    }
                     if (file != NULL) {
                        fseek(file, 0, SEEK_END);
                        long file_size = ftell(file);
                        fseek(file, 0, SEEK_SET);

                        char header[256];
                        int header_len = snprintf(header, sizeof(header),
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Type: %s\r\n"
                            "Content-Length: %ld\r\n"
                            "\r\n",
                            get_content_type(file_path),
                            file_size);

                        if (header_len > 0) {
                            SSL_write(ssl, header, header_len);

                            char body[4096];
                            size_t bytes_read;
                            while ((bytes_read = fread(body, 1, sizeof(body), file)) > 0) {
                                SSL_write(ssl, body, (int)bytes_read);
                            }
                        }
                        fclose(file);
                    } else {
                        const char *response =
                            "HTTP/1.1 404 Not Found\r\n"
                            "Content-Type: text/html\r\n"
                            "Content-Length: 18\r\n"
                            "\r\n"
                            "<h1>Not Found</h1>";
                        SSL_write(ssl, response, (int)strlen(response));
                    }
                }
            }
        }

        SSL_shutdown(ssl);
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
            if (errno == EINTR) {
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