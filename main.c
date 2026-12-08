#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include <time.h>

#define FAIL(msg) do {          \
    perror(msg);                \
    ret = -errno;               \
    goto out;                   \
} while (0)

#define CHECK_FAIL(condition, msg) do { \
    if (condition)                      \
        FAIL(msg);                      \
} while (0)

#define MAX_CONN 100
#define PING_INTERVAL_MS 10000

typedef struct {
    struct sockaddr_in sock;
    bool alive;
} Conn_list;

bool sock_in_conn(const struct sockaddr_in *node, const Conn_list *list, size_t list_n) {
    for (size_t i = 0; i < list_n; i++) {
        if (node->sin_addr.s_addr == list[i].sock.sin_addr.s_addr &&
            node->sin_family == list[i].sock.sin_family &&
            node->sin_port == list[i].sock.sin_port) {
            return true;
        }
    }
    return false;
}

void ping(int broadcast_sender_fd, struct sockaddr_in broadcast_addr, uint16_t data_port) {
    char announce[64];
    int len = snprintf(announce, sizeof(announce), "HELLO:%u", data_port);
    sendto(broadcast_sender_fd, announce, len, 0,
           (struct sockaddr *)&broadcast_addr, sizeof(broadcast_addr));
}

uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main() {
    int ret = 0;
    int fd = -1;
    int bcast_fd = -1;
    struct pollfd *poll_list = NULL;
    Conn_list *conn_list = NULL;

    struct sockaddr_in self = {
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_family = AF_INET,
        .sin_port = 0
    };

    struct sockaddr_in bcast_discovery = {
        .sin_family = AF_INET,
        .sin_port = htons(9999),
        .sin_addr.s_addr = htonl(INADDR_ANY)
    };

    CHECK_FAIL(((fd = socket(AF_INET, SOCK_DGRAM, 0)) == -1), "socket_fd");
    CHECK_FAIL(((bcast_fd = socket(AF_INET, SOCK_DGRAM, 0)) == -1), "socket_bcast_fd");

    int opt = 1;
    int broadcast = 1;
    CHECK_FAIL(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0, "setsockopt");
    CHECK_FAIL(setsockopt(bcast_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0, "setsockopt");
    CHECK_FAIL(setsockopt(bcast_fd, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast)) < 0, "setsockopt");
    CHECK_FAIL(setsockopt(bcast_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0, "setsockopt reuseport");
    CHECK_FAIL(bind(bcast_fd, (struct sockaddr *)&bcast_discovery, sizeof(bcast_discovery)) < 0, "bind bcast_fd");
    CHECK_FAIL(bind(fd, (struct sockaddr *)&self, sizeof(self)) < 0, "bind fd");

    poll_list = malloc(sizeof(struct pollfd) * MAX_CONN);
    CHECK_FAIL(poll_list == NULL, "malloc poll_list");

    poll_list[0] = (struct pollfd){ .fd = fd, .events = POLLIN };
    poll_list[1] = (struct pollfd){ .fd = bcast_fd, .events = POLLIN };
    nfds_t nfds = 2;

    conn_list = malloc(sizeof(Conn_list) * MAX_CONN);
    CHECK_FAIL(conn_list == NULL, "malloc conn_list");
    size_t conns = 0;

    struct sockaddr_in bcast_reach = {
        .sin_family = AF_INET,
        .sin_port = htons(9999),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST)
    };

    socklen_t self_len = sizeof(self);
    getsockname(fd, (struct sockaddr *)&self, &self_len);
    uint16_t self_data_port = ntohs(self.sin_port);
    printf("Listening on data port %u\n", self_data_port);

    uint64_t last_ping = now_ms();
    ping(bcast_fd, bcast_reach, self_data_port);

    char buffer[64500];

    while (1) {

        // list : list of connected peers
        // whoami : returns self
        // send <file> sends a png file rgba buffer transmitted into ascii to represent the image directly in terminal
        // stream vid
        // stream desktop
        
        uint64_t elapsed = now_ms() - last_ping;
        int timeout = (elapsed >= PING_INTERVAL_MS) ? 0 : (int)(PING_INTERVAL_MS - elapsed);

        int ready = poll(poll_list, nfds, timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            FAIL("poll");
        }

        if (now_ms() - last_ping >= PING_INTERVAL_MS) {
            ping(bcast_fd, bcast_reach, self_data_port);
            last_ping = now_ms();
        }

        if (ready > 0){
            
            if(poll_list[1].revents & POLLIN) {
                struct sockaddr_in node = {0};
                socklen_t node_len = sizeof(node);
                ssize_t n = recvfrom(poll_list[1].fd, buffer, sizeof(buffer) - 1, 0,
                                    (struct sockaddr *)&node, &node_len);
                if (n > 0) {
                    buffer[n] = '\0';
                    uint16_t peer_port = 0;
                    if (sscanf(buffer, "HELLO:%hu", &peer_port) == 1) {
                        if (peer_port != self_data_port) {
                            node.sin_port = htons(peer_port);
                            if (conns < MAX_CONN && !sock_in_conn(&node, conn_list, conns)) {
                                printf("[%s:%u] joined!\n", inet_ntoa(node.sin_addr), peer_port);
                                conn_list[conns++].sock = node;
                            }
                        }
                    }
                }
            }

            if (poll_list[0].revents & POLLIN) {
                struct sockaddr_in sender = {0};
                socklen_t sender_len = sizeof(sender);
                uint16_t peer_port = 0;
                ssize_t n = recvfrom(poll_list[0].fd, buffer, sizeof(buffer) - 1, 0,
                                    (struct sockaddr *)&sender, &sender_len);
                if (n > 0 && (buffer[n] = '\0', sscanf(buffer, "HELLO:%hu", &peer_port) != 1 )) {
                    printf("[%s:%u]: %s\n", inet_ntoa(sender.sin_addr), ntohs(sender.sin_port), buffer);
                }
            }
        }
    }
out:
    free(poll_list);
    free(conn_list);
    if (fd != -1) close(fd);
    if (bcast_fd != -1) close(bcast_fd);
    return ret;
}
