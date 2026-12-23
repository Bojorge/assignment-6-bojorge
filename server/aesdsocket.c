#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <syslog.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <pthread.h>
#include <time.h>
#include <sys/queue.h>

#ifndef SLIST_FOREACH_SAFE
#define SLIST_FOREACH_SAFE(var, head, field, tvar)                   \
    for ((var) = SLIST_FIRST((head));                                \
         (var) && ((tvar) = SLIST_NEXT((var), field), 1);            \
         (var) = (tvar))
#endif

#define PORT 9000
#define DATA_FILE "/var/tmp/aesdsocketdata"

int server_fd = -1;
volatile sig_atomic_t exit_requested = 0;

/* ---------- Lista enlazada de hilos de conexión ---------- */
typedef struct client_node {
    pthread_t tid;
    int client_fd;
    char ip_str[INET_ADDRSTRLEN];
    volatile int done;
    SLIST_ENTRY(client_node) entries;
} client_node_t;

SLIST_HEAD(client_list_head, client_node);
static struct client_list_head g_clients = SLIST_HEAD_INITIALIZER(g_clients);

/* Mutex compartido para escritura atómica en DATA_FILE */
static pthread_mutex_t g_file_mutex = PTHREAD_MUTEX_INITIALIZER;

/* ---------- Señales ---------- */
void handle_signal(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        exit_requested = 1;
        if (server_fd >= 0) {
            shutdown(server_fd, SHUT_RDWR);  /* desbloquea accept() */
        }
        syslog(LOG_INFO, "Caught signal, exiting");
    }
}

void setup_signals() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

/* ---------- Hilo de conexión ---------- */
static void *client_thread(void *arg) {
    client_node_t *node = (client_node_t *)arg;
    int client_fd = node->client_fd;
    char ip_str[INET_ADDRSTRLEN];
    strncpy(ip_str, node->ip_str, sizeof(ip_str) - 1);
    ip_str[sizeof(ip_str) - 1] = '\0';

    char *recv_buffer = NULL;
    size_t buffer_size = 0;
    char temp_buf[1024];
    ssize_t bytes_received;

    while ((bytes_received = recv(client_fd, temp_buf, sizeof(temp_buf), 0)) > 0) {
        char *new_buffer = realloc(recv_buffer, buffer_size + bytes_received + 1);
        if (!new_buffer) {
            syslog(LOG_ERR, "Memory allocation failed");
            break;
        }
        recv_buffer = new_buffer;
        memcpy(recv_buffer + buffer_size, temp_buf, bytes_received);
        buffer_size += bytes_received;
        recv_buffer[buffer_size] = '\0';

        char *newline;
        while ((newline = memchr(recv_buffer, '\n', buffer_size)) != NULL) {
            size_t packet_len = newline - recv_buffer + 1;

            /* Sección crítica: escribir + leer + enviar de forma atómica */
            pthread_mutex_lock(&g_file_mutex);

            int file_fd = open(DATA_FILE, O_RDWR | O_CREAT | O_APPEND, 0644);
            if (file_fd >= 0) {
                /* Escritura del paquete */
                ssize_t off = 0;
                while (off < (ssize_t)packet_len) {
                    ssize_t w = write(file_fd, recv_buffer + off, packet_len - (size_t)off);
                    if (w <= 0) break;
                    off += w;
                }

                /* Lectura completa del archivo y envío al cliente */
                lseek(file_fd, 0, SEEK_SET);
                char send_buf[1024];
                ssize_t file_bytes;
                while ((file_bytes = read(file_fd, send_buf, sizeof(send_buf))) > 0) {
                    ssize_t sent = 0;
                    while (sent < file_bytes) {
                        ssize_t s = send(client_fd, send_buf + sent,
                                         (size_t)(file_bytes - sent), 0);
                        if (s <= 0) { close(file_fd); goto unlock; }
                        sent += s;
                    }
                }
                close(file_fd);
            }

unlock:
            pthread_mutex_unlock(&g_file_mutex);

            size_t remaining = buffer_size - packet_len;
            memmove(recv_buffer, newline + 1, remaining);
            buffer_size = remaining;
        }
    }

    free(recv_buffer);
    close(client_fd);
    syslog(LOG_INFO, "Closed connection from %s", ip_str);
    node->done = 1;
    return NULL;
}

/* ---------- Hilo de timestamp (cada 10 s, RFC 2822) ---------- */
static void *timestamp_thread(void *arg) {
    (void)arg;

    while (!exit_requested) {
        time_t now = time(NULL);
        struct tm tm_info;
        localtime_r(&now, &tm_info);

        char tbuf[128];
        strftime(tbuf, sizeof(tbuf),
                 "%a, %d %b %Y %H:%M:%S %z", &tm_info);

        pthread_mutex_lock(&g_file_mutex);
        int fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            dprintf(fd, "timestamp:%s\n", tbuf);
            close(fd);
        }
        pthread_mutex_unlock(&g_file_mutex);

        /* Dormir 10 s en intervalos de 1 s para responder rápido a la señal */
        for (int i = 0; i < 10 && !exit_requested; i++) {
            struct timespec ts = { .tv_sec = 1, .tv_nsec = 0 };
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

/* ---------- Recolección de hilos terminados ---------- */
static void reap_finished_threads(void) {
    client_node_t *node, *tmp;
    SLIST_FOREACH_SAFE(node, &g_clients, entries, tmp) {
        if (node->done) {
            pthread_join(node->tid, NULL);
            SLIST_REMOVE(&g_clients, node, client_node, entries);
            free(node);
        }
    }
}

/* ---------- main ---------- */
int main(int argc, char *argv[]) {
    int is_daemon = 0;
    if (argc > 1 && strcmp(argv[1], "-d") == 0) {
        is_daemon = 1;
    }

    openlog("aesdsocket", LOG_PID, LOG_USER);
    setup_signals();

    struct sockaddr_in server_addr;

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == -1) {
        syslog(LOG_ERR, "Socket creation failed");
        return -1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) == -1) {
        syslog(LOG_ERR, "Bind failed");
        close(server_fd);
        return -1;
    }

    if (is_daemon) {
        pid_t pid = fork();
        if (pid < 0) {
            syslog(LOG_ERR, "Fork failed");
            close(server_fd);
            return -1;
        }
        if (pid > 0) {
            /* Padre: salir exitosamente */
            return 0;
        }
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull != -1) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
    }

    if (listen(server_fd, 10) == -1) {
        syslog(LOG_ERR, "Listen failed");
        close(server_fd);
        return -1;
    }

    /* El hilo de timestamp se crea UNA VEZ, después del fork, en el proceso padre */
    pthread_t ts_tid;
    if (pthread_create(&ts_tid, NULL, timestamp_thread, NULL) != 0) {
        syslog(LOG_ERR, "Failed to create timestamp thread");
    }

    while (!exit_requested) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd == -1) {
            if (exit_requested) break;
            continue;
        }

        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &(client_addr.sin_addr), ip_str, INET_ADDRSTRLEN);
        syslog(LOG_INFO, "Accepted connection from %s", ip_str);

        client_node_t *node = calloc(1, sizeof(*node));
        if (!node) {
            close(client_fd);
            continue;
        }
        node->client_fd = client_fd;
        strncpy(node->ip_str, ip_str, sizeof(node->ip_str) - 1);
        node->done = 0;

        if (pthread_create(&node->tid, NULL, client_thread, node) != 0) {
            syslog(LOG_ERR, "Failed to create client thread");
            close(client_fd);
            free(node);
            continue;
        }

        SLIST_INSERT_HEAD(&g_clients, node, entries);
        reap_finished_threads();
    }

    /* --- Limpieza ordenada tras recibir señal --- */
    /* 1. Esperar a que TODOS los hilos de conexión terminen */
    client_node_t *node, *tmp;
    SLIST_FOREACH_SAFE(node, &g_clients, entries, tmp) {
        pthread_join(node->tid, NULL);
        SLIST_REMOVE(&g_clients, node, client_node, entries);
        free(node);
    }

    /* 2. Esperar al hilo de timestamp */
    pthread_join(ts_tid, NULL);

    /* 3. Cerrar recursos */
    if (server_fd != -1) close(server_fd);
    pthread_mutex_destroy(&g_file_mutex);
    unlink(DATA_FILE);
    syslog(LOG_INFO, "Exited cleanly");
    closelog();

    return 0;
}

