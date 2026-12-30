#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <syslog.h>

#define PORT        9000
#define DATA_FILE   "/var/tmp/aesdsocketdata"
#define PACKET_MAX  8192    /* maximum packet size, including the newline */

/* Set to 0 by the signal handler to request shutdown. */
static volatile sig_atomic_t running = 1;

static void handle_signal(int sig)
{
    (void)sig;
    running = 0;
}

/* Write the whole buffer to a regular file, retrying on partial writes and EINTR. */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Send the whole buffer to a socket, retrying on partial sends and EINTR. */
static int send_all(int sockfd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = send(sockfd, buf, len, MSG_NOSIGNAL);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Send the entire contents of the data file to the client. */
static int echo_file(int readfd, int connfd)
{
    char buf[4096];

    if (lseek(readfd, 0, SEEK_SET) == -1)
        return -1;

    for (;;) {
        ssize_t n = read(readfd, buf, sizeof(buf));
        if (n == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return 0;
        if (send_all(connfd, buf, (size_t)n) == -1)
            return -1;
    }
}

/* Serve one connected client until it disconnects or a signal arrives.
 * Returns 0 on normal end, -1 on a fatal error for this client. */
static int serve_client(int connfd)
{
    int ret = 0;

    int filefd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (filefd == -1) {
        syslog(LOG_ERR, "open %s: %s", DATA_FILE, strerror(errno));
        return -1;
    }

    int readfd = open(DATA_FILE, O_RDONLY);
    if (readfd == -1) {
        syslog(LOG_ERR, "open %s for reading: %s", DATA_FILE, strerror(errno));
        close(filefd);
        return -1;
    }

    char *pending = malloc(PACKET_MAX);
    if (pending == NULL) {
        syslog(LOG_ERR, "malloc: %s", strerror(errno));
        close(readfd);
        close(filefd);
        return -1;
    }
    size_t plen = 0;    /* bytes currently held in pending */

    for (;;) {
        if (plen == PACKET_MAX) {
            syslog(LOG_ERR, "packet exceeds %d bytes without newline", PACKET_MAX);
            ret = -1;
            break;
        }

        ssize_t n = recv(connfd, pending + plen, PACKET_MAX - plen, 0);
        if (n == -1) {
            if (errno == EINTR) {
                if (!running)
                    break;
                continue;
            }
            syslog(LOG_ERR, "recv: %s", strerror(errno));
            ret = -1;
            break;
        }
        if (n == 0)             /* client closed the connection */
            break;

        plen += (size_t)n;

        size_t start = 0;
        int failed = 0;
        char *nl;
        while ((nl = memchr(pending + start, '\n', plen - start)) != NULL) {
            size_t pktlen = (size_t)(nl - (pending + start)) + 1;

            if (write_all(filefd, pending + start, pktlen) == -1) {
                syslog(LOG_ERR, "write %s: %s", DATA_FILE, strerror(errno));
                failed = 1;
                break;
            }
            start += pktlen;

            if (echo_file(readfd, connfd) == -1) {
                syslog(LOG_ERR, "send to client: %s", strerror(errno));
                failed = 1;
                break;
            }
        }

        if (start > 0) {
            memmove(pending, pending + start, plen - start);
            plen -= start;
        }

        if (failed) {
            ret = -1;
            break;
        }
    }

    free(pending);
    close(readfd);
    close(filefd);
    return ret;
}

int main(void)
{
    openlog("aesdsocketdata", LOG_PID, LOG_USER);

    /* Install signal handlers without SA_RESTART so blocking calls return EINTR */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, NULL) == -1 || sigaction(SIGTERM, &sa, NULL) == -1) {
        syslog(LOG_ERR, "sigaction: %s", strerror(errno));
        closelog();
        return -1;
    }

    /* 1. Create a stream (TCP) socket */
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd == -1) {
        syslog(LOG_ERR, "socket: %s", strerror(errno));
        closelog();
        return -1;
    }

    int yes = 1;
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) == -1) {
        syslog(LOG_ERR, "setsockopt: %s", strerror(errno));
        close(sockfd);
        closelog();
        return -1;
    }

    /* 2. Bind to port 9000 on all interfaces */
    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family      = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port        = htons(PORT);

    if (bind(sockfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) == -1) {
        syslog(LOG_ERR, "bind: %s", strerror(errno));
        close(sockfd);
        closelog();
        return -1;
    }

    /* 3. Mark the socket as passive */
    if (listen(sockfd, 1) == -1) {
        syslog(LOG_ERR, "listen: %s", strerror(errno));
        close(sockfd);
        closelog();
        return -1;
    }

    /* 4. Accept clients one after another until a signal is received */
    int status = 0;
    while (running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int connfd = accept(sockfd, (struct sockaddr *)&client_addr, &client_len);
        if (connfd == -1) {
            if (errno == EINTR)
                continue;
            syslog(LOG_ERR, "accept: %s", strerror(errno));
            status = -1;
            break;
        }

        /* 5. Log the client IP */
        char client_ip[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip)) == NULL) {
            syslog(LOG_ERR, "inet_ntop: %s", strerror(errno));
            close(connfd);
            status = -1;
            break;
        }
        syslog(LOG_INFO, "Accepted connection from %s", client_ip);

        /* 6. Serve this client; a failure here ends only this connection */
        serve_client(connfd);
        close(connfd);
        syslog(LOG_INFO, "closed connection from %s", client_ip);
    }

    /* 7. Clean up on shutdown */
    if (!running)
        syslog(LOG_INFO, "caught signal, exiting");

    close(sockfd);
    closelog();
    return status;
}


