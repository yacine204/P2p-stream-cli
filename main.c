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
    #include <inttypes.h>

    #include "lib/include/png.h"

    #define FAIL(msg) do {          \
        perror(msg);                \
        ret = -errno;               \
        goto out;                   \
    } while (0)

    #define CHECK_FAIL(condition, msg) do { \
        if (condition)                      \
            FAIL(msg);                      \
    } while (0)
    #define MAX_HDR 64
    #define MAX_CONN 100
    #define PING_INTERVAL_MS 10000
    #define MAX_MSG_LEN 65507
    #define MAX_PAYLOAD 1400

    typedef struct {
        struct sockaddr_in sock;
        bool alive;
    } Conn_list;

    typedef struct{
        uint32_t msg_id;
        char** chunks;
        size_t *lens;
        size_t n_chunks;
        size_t n_peers;
        struct sockaddr_in peers[MAX_CONN];
        bool acked[MAX_CONN];
        bool sent[MAX_CONN];
        int retries;
        uint32_t port;

    }pending_stream;

    typedef struct{
        uint32_t msg_id;
        char** got;
        size_t* lens;
        size_t n_chunks;
        bool* missing;
        struct sockaddr_in source;
        uint32_t port;
    }incoming_stream;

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

    char **chunking(const char *buffer, size_t len, size_t *out_nchunks, size_t **out_lens){
        size_t n_chunks = (len + MAX_PAYLOAD - 1) / MAX_PAYLOAD;

        char **chunks = malloc(n_chunks * sizeof *chunks);
        size_t *lens = malloc(n_chunks * sizeof *lens);
        if (!chunks || !lens) { free(chunks); free(lens); return NULL; }

        size_t off = 0;
        for (size_t i = 0; i < n_chunks; i++) {
            size_t n = (len - off < MAX_PAYLOAD) ? (len - off) : MAX_PAYLOAD;
            chunks[i] = malloc(n);
            if (!chunks[i]) {
                for (size_t j = 0; j < i; j++) free(chunks[j]);
                free(chunks); free(lens);
                return NULL;
            }
            memcpy(chunks[i], buffer + off, n);
            lens[i] = n;
            off += n;
        }

        *out_nchunks = n_chunks;
        *out_lens    = lens;
        return chunks;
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
        poll_list[2] = (struct pollfd){ .fd=STDIN_FILENO, .events = POLLIN};
        nfds_t nfds = 3;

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

        char buffer[MAX_MSG_LEN+1];
        

        FILE *f;
        pending_stream ps[MAX_CONN]; 
        incoming_stream *is = malloc(sizeof(incoming_stream)*MAX_CONN);

        if(!is){
            perror("incoming_stream: malloc");
        }

        int ps_count = 0; //pending stream count
        int in_count = 0; // incoming stream count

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
                    if (n > 0){
                        buffer[n]='\0';
                        
                        char verb[16];
                        static char logbuf[8192];
                        static size_t loglen;
                        int have_verb = (sscanf(buffer, "%15s", verb) == 1);
                        if (have_verb) {
                            int w = snprintf(logbuf + loglen, sizeof logbuf - loglen,
                                            "[recv %zd bytes %s from %s:%u]\n",
                                            n, verb, inet_ntoa(sender.sin_addr), ntohs(sender.sin_port));
                            if (w > 0) loglen += (size_t)w;
                            if (loglen > sizeof logbuf - 256) {
                                fwrite(logbuf, 1, loglen, stderr);
                                loglen = 0;
                            }
                        }
                        if (sscanf(buffer, "%15s", verb) == 1) {
                            if (strcmp(verb, "ANNOUNCE") == 0) {
                                uint32_t port, id;
                                char filename[1024];
                                size_t n_chunk;
                                if (sscanf(buffer, "ANNOUNCE %u %u %255s %zu",
                                        &port, &id, filename, &n_chunk) == 4) {
                                    char ack[64];
                                    int alen = snprintf(ack, sizeof ack, "ACK %u", id);
                                    sendto(fd, ack, alen, 0, (struct sockaddr *)&sender, sender_len);

                                    is[in_count] = (incoming_stream){
                                        .msg_id = id,
                                        .n_chunks = n_chunk,
                                        .source = sender,
                                        .port = port,
                                        .got = calloc(n_chunk, sizeof(char *)),
                                        .missing = malloc(n_chunk * sizeof(bool)),
                                        .lens = calloc(n_chunk, sizeof(size_t))
                                    };

                                    if(!is[in_count].got || !is[in_count].missing){
                                        perror("alloc incoming");
                                        free(is[in_count].got);
                                        free(is[in_count].missing);
                                    }else{
                                        for (size_t k = 0; k < n_chunk; k++)
                                            is[in_count].missing[k] = true;
                                        in_count++;
                                    }
                                }
                            } else if (strcmp(verb, "ACK") == 0) {
                                uint32_t id;
                                if(sscanf(buffer,"ACK %u", &id)==1){
                                    int idx=-1;
                                    for (int i=0 ; i<ps_count; i++){
                                        if(ps[i].msg_id==id) {idx=i; break;}
                                    }

                                    if(idx<0){
                                        fprintf(stderr, "ACK for unknown msg_id %u\n", id);
                                    }else{
                                        int peer = -1;
                                        for(size_t c=0; c<ps[idx].n_peers; c++){
                                            if(ps[idx].peers[c].sin_addr.s_addr == sender.sin_addr.s_addr &&
                                                ps[idx].peers[c].sin_port == sender.sin_port){
                                                    peer = (int)c;
                                                    break;
                                                }
                                        }

                                        if(peer<0){
                                            fprintf(stderr, "Ack from unknown peer\n");
                                        }else{
                                            ps[idx].acked[peer]=true;
                                            for(size_t i=0; i<ps[idx].n_chunks; i++){
                                                char hdr[64];
                                                int hlen = snprintf(hdr, sizeof hdr, "CHUNK %u %zu %zu ", id, i, ps[idx].n_chunks);
                                                size_t total = (size_t)hlen + ps[idx].lens[i];
                                                char *pkt = malloc(total);
                                                if(!pkt) {perror("malloc"); break;}
                                                memcpy(pkt, hdr, hlen);
                                                memcpy(pkt + hlen, ps[idx].chunks[i], ps[idx].lens[i]);
                                                ssize_t s = sendto(fd, pkt, total, 0, (struct sockaddr *)&sender, sender_len);
                                                if (s < 0) perror("sendto chunk");
                                                else if ((size_t)s != total)
                                                    fprintf(stderr, "short send %zd/%zu\n", s, total);
                                                free(pkt);
                                                usleep(300);
                                            }
                                        }

                                    }

                                }
                            }else if (strcmp(verb, "CHUNK") == 0) {
                                uint32_t id;
                                size_t chunk_idx, n_chunks;
                                int consumed = 0;
                                int in_s_idx = -1; // incoming stream idx
                                if (sscanf(buffer, "CHUNK %u %zu %zu %n", &id, &chunk_idx, &n_chunks, &consumed) == 3) {
                                    // find incoming_stream by id
                                    for(int i=0; i<in_count; i++){
                                        if(is[i].msg_id == id){
                                            in_s_idx = i;
                                            break;
                                        }
                                    }   
                                    char *payload = buffer + consumed;
                                    size_t payload_len = (size_t)n - (size_t)consumed;
                                    if(in_s_idx>=0 && chunk_idx < is[in_s_idx].n_chunks){
                                        if(!is[in_s_idx].got[chunk_idx]){
                                            is[in_s_idx].got[chunk_idx] = malloc(payload_len);
                                            if (!is[in_s_idx].got[chunk_idx]){
                                                perror("malloc: is[in_s_idx].got[chunk_idx].");
                                                continue;
                                            }
                                            memcpy(is[in_s_idx].got[chunk_idx], payload, payload_len);
                                            is[in_s_idx].lens[chunk_idx] = payload_len;
                                            is[in_s_idx].missing[chunk_idx] = false;
                                            char confirm[1024];
                                            int len = snprintf(confirm, sizeof confirm, "GOT CHUNK id:%"PRIu32" chunk_idx: %zu", id, chunk_idx);
                                            sendto(fd, confirm, len, 0, (struct sockaddr*)&is[in_s_idx].source, sizeof(is[in_s_idx].source));
                                        }
                                    bool complete = true;
                                    for (size_t i = 0; i < is[in_s_idx].n_chunks; i++)
                                        if (is[in_s_idx].missing[i]) { complete = false; break; }
                                    if(complete){
                                        fprintf(stderr, "stream %"PRIu32" complete %zu chunks\n", is[in_s_idx].msg_id, is[in_s_idx].n_chunks);
                                        
                                        for (size_t i = 0; i < is[in_s_idx].n_chunks; i++){
                                            fwrite(is[in_s_idx].got[i], 1, is[in_s_idx].lens[i], stdout);
                                            free(is[in_s_idx].got[i]);
                                        }
                                        putchar('\n');
                                        fflush(stdout);
                                        free(is[in_s_idx].got);
                                        free(is[in_s_idx].lens);
                                        free(is[in_s_idx].missing);
                                        is[in_s_idx] = is[in_count - 1];
                                        in_count--;        
                                    }
                                    }
                                }
                            }
                        }
                    } 
                }

                if(poll_list[2].revents & POLLIN) {
                    char cmd[256];
                    if(fgets(cmd, sizeof cmd, stdin)!=NULL){
                        cmd[strcspn(cmd,"\r\n")] = '\0';
                        if(strcmp(cmd,"list")==0){
                            if(conns==0){
                                printf("empty list...\n");
                            }else{
                                //printf("%ld\n", conns);
                                for(int i=0; i<conns; i++){
                                    printf("%s:%d\n", inet_ntoa(conn_list[i].sock.sin_addr), ntohs(conn_list[i].sock.sin_port));
                                }
                            }
                        }else{
                            char *action = strtok(cmd, " \n");
                            if(action!=NULL && strcmp(action, "stream")==0){
                                char *filename = strtok(NULL, "\n");
                                if(filename!=NULL){
                                    if((f=fopen(filename, "rb"))==NULL){
                                        perror("fopen");
                                        continue;
                                    }

                                    unsigned char header[12];
                                    size_t header_read = fread(header, 1, 12, f);
                                    fseek(f, 0, SEEK_SET);

                                    if (header_read < 8) {
                                        printf("File too small\n");
                                        fclose(f);
                                        continue;
                                    }
                                    
                                    if(is_png_file(header)){
                                        char *buffer = file_buffer_png(f);
                                        fclose(f);
                                        if (!buffer) { printf("Failed to read PNG file\n"); continue; }

                                        if (!verify_png_header(buffer, true)) {
                                            printf("Not a valid PNG file\n");
                                            free(buffer);
                                            return 1;
                                        }

                                        Png *png = extract_png_structure(buffer);
                                        //debug_png_info(png);

                                        Idat *assembled = assemble_idat(png);
                                        int bpp = get_bytes_per_pixel(png->color_type);
                                        unsigned long expected_size = png->height * (1 + (png->width * bpp));
                                        unsigned char *decompressed = decompress_assembled_idat(assembled, expected_size, false);
                                        char *ascii_string;
                                        if (decompressed) {
                                            defilter_png(decompressed, png, bpp);
                                            ascii_string = convert_png_to_ascii_string(decompressed, png);
                                            //free(decompressed);
                                        }

                                        if (assembled) {
                                            if (assembled->chunk_data) free(assembled->chunk_data);
                                            free(assembled);
                                        }
                                        //printf("%s\n", ascii_string);
                                        ssize_t sent;
                                        
                                        size_t ascii_string_len = strlen(ascii_string)-1;

                                        
                                        if(ascii_string_len>MAX_MSG_LEN){
                                            //printf("msg too big\n");
                                            size_t n_chunks;
                                            size_t *chunk_lens;
                                            char **chunks = chunking(ascii_string, strlen(ascii_string), &n_chunks, &chunk_lens);
                                            char announce[1024];
                                            // ANNOUNCE <ADDR:PORT> <FILE_NAME> <N_CHUNKS>
                                            static uint32_t next_msg_id = 0;
                                            uint32_t msg_id = next_msg_id++;

                                            int len = snprintf(announce, sizeof announce, "ANNOUNCE %d %"PRIu32 " %s %zu", ntohs(self.sin_port), msg_id, filename, n_chunks);
                                            if(len<0){
                                                perror("snprintf");
                                                continue;
                                            }

                                            ps[ps_count] = (pending_stream){
                                                .chunks=chunks, 
                                                .msg_id=msg_id,
                                                .n_chunks=n_chunks,
                                                .lens=chunk_lens,
                                                .n_peers=conns,
                                                .retries=0,
                                            };

                                            memset(ps[ps_count].sent, 0, MAX_CONN);
                                            memset(ps[ps_count].acked, 0, MAX_CONN);

                                            for (size_t c = 0; c < conns; c++) {
                                                ps[ps_count].peers[c] = conn_list[c].sock;
                                                sendto(fd, announce, len, 0, (struct sockaddr*)&conn_list[c].sock, sizeof(conn_list[c].sock));
                                                
                                                // for (size_t j = 0; j < n_chunks; j++) {
                                                //     ssize_t sent = sendto(fd, chunks[j], chunk_lens[j], 0,
                                                //                         (struct sockaddr *)&conn_list[c].sock,
                                                //                         sizeof(conn_list[c].sock));
                                                //     if (sent < 0) {
                                                //         perror("sendto");
                                                //         // todo: mark dead
                                                //     } else if ((size_t)sent != chunk_lens[j]) {
                                                //         fprintf(stderr, "short send: %zd of %zu\n", sent, chunk_lens[j]);
                                                //     }
                                                // }
                                            }

                                            ps_count++;
                                        }else{
                                            for (size_t i = 0; i < conns; i++) {
                                                if((sent = sendto(
                                                    fd, ascii_string, strlen(ascii_string), 0,
                                                    (struct sockaddr *)&conn_list[i].sock, sizeof(conn_list[i].sock)))<0){perror("sendto");}
                                                printf("Sent %zd bytes to %s:%u\n",
                                                            sent,
                                                            inet_ntoa(conn_list[i].sock.sin_addr),
                                                            ntohs(conn_list[i].sock.sin_port));
                                                }
                                        }

                                    }else{
                                        printf("isnt png\n");
                                    }
                                }
                            }
                            
                        }
                    }
                }
            }
        }
    out:
        free(poll_list);
        free(conn_list);
        free(is);
        if (fd != -1) close(fd);
        if (bcast_fd != -1) close(bcast_fd);
        return ret;
    }
