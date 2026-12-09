// 팀원: 김원준 (22011679) - server.c 소켓 프로그래밍 담당
// 팀원: 김성주 (22011743) - client.c 소켓 프로그래밍 담당

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>

#include <ev.h>
#include <uthash.h>

#include <quiche.h>

#include "file_name.h"

#define LOCAL_CONN_ID_LEN 16

#define MAX_DATAGRAM_SIZE 1200
#define MAX_BODY (128 * 1024)
#define MAX_ITEMS 100
#define MAX_FILE_BYTES (16ULL * 1024 * 1024 * 1024)
#define FILE_CHUNK 16384
#define MAX_PARTICIPANTS 32
#define PRESENCE_SECONDS 15

// UDP 소켓은 직접 다루고 QUIC/TLS/HTTP/3의 프로토콜 상태는 quiche가 관리한다.
// 서버는 하나의 공용 방을 제공한다. 채팅 기록은 메모리, 일반 파일은 data/에 저장한다.

// HTTP/3 스트림마다 request 하나를 둔다. 일반 파일은 임시 파일에 바로 쓰고,
// 짧은 메시지·사진·음성만 body에 모은다.
struct request {
    int64_t stream_id;
    char method[8];
    char path[64];
    char user[32];
    char client_id[33];
    char content_type[32];
    char content_length[32];
    char file_name_hex[H3_FILE_NAME_HEX_MAX + 1];
    uint8_t *body;
    size_t body_len;
    bool too_large;
    bool blob;
    bool failed;
    bool disk_error;
    int file_fd;
    char file_id[33];
    char temp_path[PATH_MAX];
    uint64_t expected_size;
    uint64_t received_size;
    struct request *next;
};

// 응답 본문도 스트림별로 위치를 기억한다. QUIC 흐름 제어로 전송이 막히면
// 다음 UDP/타이머 이벤트에서 이 위치부터 다시 보낸다.
struct response {
    int64_t stream_id;
    uint8_t *body;
    uint64_t len;
    uint64_t offset;
    int file_fd;
    uint8_t file_buf[FILE_CHUNK];
    size_t file_buf_len;
    size_t file_buf_offset;
    struct response *next;
};

// 최근 이벤트 100개는 메모리에만 있다. 파일 데이터와 이름 정보는 별도 디스크 파일이다.
struct item {
    int id;
    char kind[8];
    char user[32];
    char content_type[32];
    uint8_t *body;
    size_t body_len;
    uint64_t file_size;
    char file_name[H3_FILE_NAME_MAX + 1];
};

static struct item items[MAX_ITEMS];
static size_t item_count = 0;
static int next_id = 1;
static char data_dir[PATH_MAX];

// 접속자는 임시 클라이언트 ID로 추적하며 마지막 /events 조회 시각을 갱신한다.
// 닉네임과 ID는 로그인·사용자 인증 수단이 아니다.
struct participant {
    char id[33];
    char user[32];
    time_t last_seen;
};
static struct participant participants[MAX_PARTICIPANTS];

#define MAX_TOKEN_LEN \
    sizeof("quiche") - 1 + \
    sizeof(struct sockaddr_storage) + \
    QUICHE_MAX_CONN_ID_LEN

struct connections {
    int sock;

    struct sockaddr *local_addr;
    socklen_t local_addr_len;

    struct conn_io *h;
};

// QUIC 연결 하나에 HTTP/3 상태, 요청·응답 목록, 재전송 타이머를 묶는다.
struct conn_io {
    ev_timer timer;

    int sock;

    uint8_t cid[LOCAL_CONN_ID_LEN];

    quiche_conn *conn;
    quiche_h3_conn *http3;

    struct request *requests;
    struct response *responses;

    struct sockaddr_storage peer_addr;
    socklen_t peer_addr_len;

    UT_hash_handle hh;
};

static quiche_config *config = NULL;

static quiche_h3_config *http3_config = NULL;

static struct connections *conns = NULL;

static void timeout_cb(EV_P_ ev_timer *w, int revents);

static void flush_egress(struct ev_loop *loop, struct conn_io *conn_io) {
    // quiche가 암호화·패킷화한 바이트를 꺼내 실제 UDP sendto()로 보낸다.
    // 모두 보낸 후에는 quiche가 알려준 시점에 타이머를 맞춰 손실 재전송을 처리한다.
    static uint8_t out[MAX_DATAGRAM_SIZE];

    quiche_send_info send_info;

    while (1) {
        ssize_t written = quiche_conn_send(conn_io->conn, out, sizeof(out),
                                           &send_info);

        if (written == QUICHE_ERR_DONE) {
            break;
        }

        if (written < 0) {
            fprintf(stderr, "failed to create packet: %zd\n", written);
            return;
        }

        ssize_t sent = sendto(conn_io->sock, out, written, 0,
                              (struct sockaddr *) &conn_io->peer_addr,
                              conn_io->peer_addr_len);
        if (sent != written) {
            perror("failed to send");
            return;
        }

    }

    double t = quiche_conn_timeout_as_nanos(conn_io->conn) / 1e9f;
    conn_io->timer.repeat = t;
    ev_timer_again(loop, &conn_io->timer);
}

static void mint_token(const uint8_t *dcid, size_t dcid_len,
                       struct sockaddr_storage *addr, socklen_t addr_len,
                       uint8_t *token, size_t *token_len) {
    // shortcut: 이 Retry 토큰은 위조 가능하다; 공개 서비스에서는 서명 토큰으로 교체한다.
    // 클라이언트 주소와 최초 연결 ID를 넣어 Retry 응답 뒤 같은 주소인지 확인한다.
    // 이 검사는 QUIC 주소 검증일 뿐 채팅 사용자 인증을 제공하지 않는다.
    memcpy(token, "quiche", sizeof("quiche") - 1);
    memcpy(token + sizeof("quiche") - 1, addr, addr_len);
    memcpy(token + sizeof("quiche") - 1 + addr_len, dcid, dcid_len);

    *token_len = sizeof("quiche") - 1 + addr_len + dcid_len;
}

static bool validate_token(const uint8_t *token, size_t token_len,
                           struct sockaddr_storage *addr, socklen_t addr_len,
                           uint8_t *odcid, size_t *odcid_len) {
    // Retry를 거쳐 돌아온 패킷인지 검사하고 원래 목적지 연결 ID를 복원한다.
    if ((token_len < sizeof("quiche") - 1) ||
         memcmp(token, "quiche", sizeof("quiche") - 1)) {
        return false;
    }

    token += sizeof("quiche") - 1;
    token_len -= sizeof("quiche") - 1;

    if ((token_len < addr_len) || memcmp(token, addr, addr_len)) {
        return false;
    }

    token += addr_len;
    token_len -= addr_len;

    if (*odcid_len < token_len) {
        return false;
    }

    memcpy(odcid, token, token_len);
    *odcid_len = token_len;

    return true;
}

static uint8_t *gen_cid(uint8_t *cid, size_t cid_len) {
    // 연결 ID와 파일 ID에 쓰는 임의 바이트를 운영체제 난수원에서 읽는다.
    int rng = open("/dev/urandom", O_RDONLY);
    if (rng < 0) {
        perror("failed to open /dev/urandom");
        return NULL;
    }

    ssize_t rand_len = read(rng, cid, cid_len);
    close(rng);
    if (rand_len != (ssize_t) cid_len) {
        perror("failed to create connection ID");
        return NULL;
    }

    return cid;
}

static struct conn_io *create_conn(uint8_t *scid, size_t scid_len,
                                   uint8_t *odcid, size_t odcid_len,
                                   struct sockaddr *local_addr,
                                   socklen_t local_addr_len,
                                   struct sockaddr_storage *peer_addr,
                                   socklen_t peer_addr_len)
{
    // 주소 검증을 통과한 클라이언트만 quiche_accept()로 연결 상태를 만든다.
    // CID 해시 테이블은 이후 UDP 패킷을 해당 연결로 빠르게 돌려준다.
    struct conn_io *conn_io = calloc(1, sizeof(*conn_io));
    if (conn_io == NULL) {
        fprintf(stderr, "failed to allocate connection IO\n");
        return NULL;
    }

    if (scid_len != LOCAL_CONN_ID_LEN) {
        fprintf(stderr, "failed, scid length too short\n");
    }

    memcpy(conn_io->cid, scid, LOCAL_CONN_ID_LEN);

    quiche_conn *conn = quiche_accept(conn_io->cid, LOCAL_CONN_ID_LEN,
                                      odcid, odcid_len,
                                      local_addr,
                                      local_addr_len,
                                      (struct sockaddr *) peer_addr,
                                      peer_addr_len,
                                      config);

    if (conn == NULL) {
        fprintf(stderr, "failed to create connection\n");
        free(conn_io);
        return NULL;
    }

    conn_io->sock = conns->sock;
    conn_io->conn = conn;

    memcpy(&conn_io->peer_addr, peer_addr, peer_addr_len);
    conn_io->peer_addr_len = peer_addr_len;

    ev_init(&conn_io->timer, timeout_cb);
    conn_io->timer.data = conn_io;

    HASH_ADD(hh, conns->h, cid, LOCAL_CONN_ID_LEN, conn_io);


    return conn_io;
}

static int for_each_header(uint8_t *name, size_t name_len,
                           uint8_t *value, size_t value_len,
                           void *argp) {
    // 필요한 HTTP 헤더만 고정 크기 버퍼에 복사한다. 지나치게 긴 값은 실패로 표시해
    // 요청 경로나 파일 이름이 잘린 채 처리되지 않도록 한다.
    struct request *req = argp;
    char *dest = NULL;
    size_t cap = 0;
    if (name_len == 7 && memcmp(name, ":method", 7) == 0) {
        dest = req->method; cap = sizeof(req->method);
    } else if (name_len == 5 && memcmp(name, ":path", 5) == 0) {
        dest = req->path; cap = sizeof(req->path);
    } else if (name_len == 6 && memcmp(name, "x-user", 6) == 0) {
        dest = req->user; cap = sizeof(req->user);
    } else if (name_len == 11 && memcmp(name, "x-client-id", 11) == 0) {
        dest = req->client_id; cap = sizeof(req->client_id);
    } else if (name_len == 12 && memcmp(name, "content-type", 12) == 0) {
        dest = req->content_type; cap = sizeof(req->content_type);
    } else if (name_len == 14 && memcmp(name, "content-length", 14) == 0) {
        dest = req->content_length; cap = sizeof(req->content_length);
    } else if (name_len == 11 && memcmp(name, "x-file-name", 11) == 0) {
        dest = req->file_name_hex; cap = sizeof(req->file_name_hex);
    }
    if (dest != NULL && value_len < cap) {
        memcpy(dest, value, value_len);
        dest[value_len] = '\0';
    } else if (dest != NULL) req->failed = true;

    return 0;
}

static struct request *find_request(struct conn_io *conn_io, int64_t stream_id) {
    for (struct request *r = conn_io->requests; r != NULL; r = r->next) {
        if (r->stream_id == stream_id) return r;
    }
    return NULL;
}

static void remove_request(struct conn_io *conn_io, int64_t stream_id) {
    // 요청 종료·취소·연결 끊김 때 임시 업로드 파일을 지워 미완성 파일을 남기지 않는다.
    struct request **p = &conn_io->requests;
    while (*p != NULL) {
        if ((*p)->stream_id == stream_id) {
            struct request *old = *p;
            *p = old->next;
            if (old->file_fd >= 0) close(old->file_fd);
            if (old->temp_path[0] != '\0') unlink(old->temp_path);
            free(old->body);
            free(old);
            return;
        }
        p = &(*p)->next;
    }
}

static void send_pending_responses(struct conn_io *conn_io) {
    // 파일을 16KiB씩 읽는다. quiche가 일부 바이트만 받으면 버퍼와 offset을 유지해
    // 같은 바이트를 중복 전송하거나 건너뛰지 않는다.
    struct response **p = &conn_io->responses;
    while (*p != NULL) {
        struct response *r = *p;
        while (r->offset < r->len) {
            const uint8_t *data;
            size_t chunk;
            if (r->file_fd >= 0) {
                if (r->file_buf_offset == r->file_buf_len) {
                    size_t want = r->len - r->offset > FILE_CHUNK ?
                                  FILE_CHUNK : (size_t) (r->len - r->offset);
                    ssize_t read_len = read(r->file_fd, r->file_buf, want);
                    if (read_len <= 0) {
                        perror("failed to read stored file");
                        r->len = r->offset;
                        break;
                    }
                    r->file_buf_len = (size_t) read_len;
                    r->file_buf_offset = 0;
                }
                data = r->file_buf + r->file_buf_offset;
                chunk = r->file_buf_len - r->file_buf_offset;
            } else {
                data = r->body + (size_t) r->offset;
                chunk = (size_t) (r->len - r->offset);
                if (chunk > 4096) chunk = 4096;
            }
            ssize_t n = quiche_h3_send_body(conn_io->http3, conn_io->conn,
                                            r->stream_id, data, chunk, false);
            if (n > 0) {
                r->offset += (size_t) n;
                if (r->file_fd >= 0) r->file_buf_offset += (size_t) n;
            }
            if (n <= 0 || (size_t) n < chunk) break;
        }
        if (r->offset == r->len) {
            // 모든 바이트를 보낸 뒤 FIN으로 이 HTTP/3 스트림을 끝낸다.
            ssize_t n = quiche_h3_send_body(conn_io->http3, conn_io->conn,
                                            r->stream_id, NULL, 0, true);
            if (n == 0) {
                *p = r->next;
                if (r->file_fd >= 0) close(r->file_fd);
                free(r->body);
                free(r);
                continue;
            }
        }
        p = &r->next;
    }
}

static void reply(struct conn_io *conn_io, int64_t stream_id,
                  const char *status, const char *content_type,
                  const uint8_t *body, size_t body_len) {
    // 짧은 응답은 Content-Length를 붙이고 전송 큐에 본문을 복사한다.
    // 호출자가 스택 문자열을 넘겨도 비동기 송신이 끝날 때까지 내용이 유지된다.
    char length[24];
    snprintf(length, sizeof(length), "%zu", body_len);
    quiche_h3_header headers[] = {
        { (uint8_t *) ":status", 7, (uint8_t *) status, strlen(status) },
        { (uint8_t *) "content-type", 12, (uint8_t *) content_type, strlen(content_type) },
        { (uint8_t *) "content-length", 14, (uint8_t *) length, strlen(length) },
    };
    if (quiche_h3_send_response(conn_io->http3, conn_io->conn, stream_id,
                                headers, 3, body_len == 0) < 0) return;
    if (body_len != 0) {
        struct response *r = calloc(1, sizeof(*r));
        if (r == NULL) return;
        r->file_fd = -1;
        r->body = malloc(body_len);
        if (r->body == NULL) { free(r); return; }
        memcpy(r->body, body, body_len);
        r->len = body_len;
        r->stream_id = stream_id;
        r->next = conn_io->responses;
        conn_io->responses = r;
        send_pending_responses(conn_io);
    }
}

static bool valid_file_id(const char *id) {
    if (strlen(id) != 32) return false;
    for (size_t i = 0; i < 32; i++) {
        if (!((id[i] >= '0' && id[i] <= '9') ||
              (id[i] >= 'a' && id[i] <= 'f'))) return false;
    }
    return true;
}

static bool parse_file_size(const char *text, uint64_t *size) {
    // Content-Length를 정수 오버플로 없이 읽고 한 파일의 16GiB 상한을 확인한다.
    if (*text == '\0') return false;
    uint64_t value = 0;
    for (const char *p = text; *p != '\0'; p++) {
        if (*p < '0' || *p > '9' || value > (MAX_FILE_BYTES - (*p - '0')) / 10)
            return false;
        value = value * 10 + (*p - '0');
    }
    *size = value;
    return true;
}

static void reply_file(struct conn_io *conn_io, int64_t stream_id,
                       const char *id) {
    // /blob/<ID>는 data/<ID>를 직접 읽는다. 이름이 있는 파일만 <ID>.name에서
    // 인코딩된 이름을 읽어 응답 헤더에 추가한다. 옛 파일은 이름 없이 계속 받을 수 있다.
    char file_path[PATH_MAX];
    if (snprintf(file_path, sizeof(file_path), "%s/%s", data_dir, id) >= (int) sizeof(file_path))
        return;
    int fd = open(file_path, O_RDONLY | O_NOFOLLOW);
    struct stat statbuf;
    if (fd < 0 || fstat(fd, &statbuf) != 0 || !S_ISREG(statbuf.st_mode)) {
        if (fd >= 0) close(fd);
        reply(conn_io, stream_id, "404", "text/plain", (uint8_t *) "not found\n", 10);
        return;
    }
    struct response *r = calloc(1, sizeof(*r));
    if (r == NULL) { close(fd); return; }
    char length[32];
    snprintf(length, sizeof(length), "%" PRIu64, (uint64_t) statbuf.st_size);
    char name_hex[H3_FILE_NAME_HEX_MAX + 1] = {0};
    char name_path[PATH_MAX];
    if (snprintf(name_path, sizeof(name_path), "%s/%s.name", data_dir, id) <
        (int) sizeof(name_path)) {
        int name_fd = open(name_path, O_RDONLY | O_NOFOLLOW);
        if (name_fd >= 0) {
            struct stat name_stat;
            if (fstat(name_fd, &name_stat) == 0 && S_ISREG(name_stat.st_mode) &&
                name_stat.st_size > 0 && name_stat.st_size <= H3_FILE_NAME_HEX_MAX) {
                size_t total = 0;
                while (total < (size_t) name_stat.st_size) {
                    ssize_t n = read(name_fd, name_hex + total,
                                     (size_t) name_stat.st_size - total);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    total += (size_t) n;
                }
                char decoded[H3_FILE_NAME_MAX + 1];
                if (total != (size_t) name_stat.st_size ||
                    !h3_file_name_decode(name_hex, total, decoded)) name_hex[0] = '\0';
            }
            close(name_fd);
        }
    }
    quiche_h3_header headers[] = {
        { (uint8_t *) ":status", 7, (uint8_t *) "200", 3 },
        { (uint8_t *) "content-type", 12, (uint8_t *) "application/octet-stream", 24 },
        { (uint8_t *) "content-length", 14, (uint8_t *) length, strlen(length) },
        { (uint8_t *) "x-file-name", 11, (uint8_t *) name_hex, strlen(name_hex) },
    };
    size_t header_count = name_hex[0] ? 4 : 3;
    if (quiche_h3_send_response(conn_io->http3, conn_io->conn, stream_id,
                                headers, header_count, statbuf.st_size == 0) < 0) {
        close(fd); free(r); return;
    }
    if (statbuf.st_size == 0) { close(fd); free(r); return; }
    r->stream_id = stream_id;
    r->file_fd = fd;
    r->len = (uint64_t) statbuf.st_size;
    r->next = conn_io->responses;
    conn_io->responses = r;
    send_pending_responses(conn_io);
}

static bool valid_user(const char *user) {
    size_t n = strlen(user);
    if (n == 0 || n > 20) return false;
    for (size_t i = 0; i < n; i++) {
        if (!((user[i] >= 'a' && user[i] <= 'z') ||
              (user[i] >= 'A' && user[i] <= 'Z') ||
              (user[i] >= '0' && user[i] <= '9') || user[i] == '_')) return false;
    }
    return true;
}

static struct item *new_item(void) {
    // 이벤트가 100개를 넘으면 가장 오래된 기록을 버린다. 디스크 파일은 삭제하지 않는다.
    if (item_count == MAX_ITEMS) {
        free(items[0].body);
        memmove(items, items + 1, (MAX_ITEMS - 1) * sizeof(items[0]));
        item_count--;
    }
    struct item *it = &items[item_count++];
    memset(it, 0, sizeof(*it));
    it->id = next_id++;
    return it;
}

static struct participant *find_participant(const char *id) {
    for (size_t i = 0; i < MAX_PARTICIPANTS; i++)
        if (participants[i].id[0] != '\0' && strcmp(participants[i].id, id) == 0)
            return &participants[i];
    return NULL;
}

static void presence_event(const char *user, const char *kind) {
    struct item *it = new_item();
    snprintf(it->user, sizeof(it->user), "%s", user);
    snprintf(it->kind, sizeof(it->kind), "%s", kind);
}

static void expire_participants(void) {
    // 접속 상태는 영구 연결이 아니라 마지막 /events 요청 시각으로 판단한다.
    // 15초 넘게 조회하지 않으면 left 이벤트를 만들고 닉네임을 다시 쓸 수 있게 한다.
    time_t now = time(NULL);
    for (size_t i = 0; i < MAX_PARTICIPANTS; i++) {
        struct participant *p = &participants[i];
        if (p->id[0] != '\0' && now - p->last_seen > PRESENCE_SECONDS) {
            presence_event(p->user, "left");
            memset(p, 0, sizeof(*p));
        }
    }
}

static size_t online_count(void) {
    size_t count = 0;
    for (size_t i = 0; i < MAX_PARTICIPANTS; i++)
        if (participants[i].id[0] != '\0') count++;
    return count;
}

static void open_blob_request(struct request *req) {
    // /blob 헤더를 받자마자 크기·이름을 검사하고 data/.<ID>.part를 만든다.
    // 본문은 메모리에 쌓지 않고 이 파일로 흘려 보낸다.
    req->blob = true;
    if (req->failed || !valid_user(req->user) ||
        !parse_file_size(req->content_length, &req->expected_size)) {
        req->failed = true;
        return;
    }
    if (req->file_name_hex[0]) {
        char decoded[H3_FILE_NAME_MAX + 1];
        if (!h3_file_name_decode(req->file_name_hex,
                                 strlen(req->file_name_hex), decoded)) {
            req->failed = true;
            return;
        }
    }
    for (int attempt = 0; attempt < 5; attempt++) {
        uint8_t random_id[16];
        if (gen_cid(random_id, sizeof(random_id)) == NULL) break;
        for (size_t i = 0; i < sizeof(random_id); i++)
            snprintf(req->file_id + i * 2, 3, "%02x", random_id[i]);
        if (snprintf(req->temp_path, sizeof(req->temp_path), "%s/.%s.part",
                     data_dir, req->file_id) >= (int) sizeof(req->temp_path)) break;
        req->file_fd = open(req->temp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (req->file_fd >= 0) return;
        if (errno != EEXIST) break;
    }
    req->temp_path[0] = '\0';
    req->failed = true;
    req->disk_error = true;
}

static void handle_request(struct conn_io *conn_io, struct request *req) {
    // HTTP/3 스트림의 FINISHED 이벤트 뒤 요청 본문 길이를 확인하고 경로별로 처리한다.
    // 온라인 목록과 최근 이벤트는 메모리, 완성된 일반 파일은 data/에 보관한다.
    expire_participants();
    if (strcmp(req->method, "POST") == 0 &&
        (strcmp(req->path, "/join") == 0 || strcmp(req->path, "/leave") == 0)) {
        // 같은 닉네임의 중복 입장을 막고 /leave에는 해당 ID·닉네임을 요구한다.
        if (!valid_user(req->user) || !valid_file_id(req->client_id)) {
            reply(conn_io, req->stream_id, "400", "text/plain", (uint8_t *) "invalid identity\n", 17);
            return;
        }
        struct participant *p = find_participant(req->client_id);
        if (strcmp(req->path, "/leave") == 0) {
            if (p == NULL || strcmp(p->user, req->user) != 0) {
                reply(conn_io, req->stream_id, "404", "text/plain", (uint8_t *) "not joined\n", 11);
                return;
            }
            presence_event(p->user, "left");
            memset(p, 0, sizeof(*p));
            reply(conn_io, req->stream_id, "200", "text/plain", (uint8_t *) "left\n", 5);
            return;
        }
        if (p != NULL) {
            if (strcmp(p->user, req->user) != 0) {
                reply(conn_io, req->stream_id, "409", "text/plain", (uint8_t *) "ID already joined\n", 18);
                return;
            }
            p->last_seen = time(NULL);
            reply(conn_io, req->stream_id, "200", "text/plain", (uint8_t *) "joined\n", 7);
            return;
        }
        for (size_t i = 0; i < MAX_PARTICIPANTS; i++) {
            if (strcmp(participants[i].user, req->user) == 0) {
                reply(conn_io, req->stream_id, "409", "text/plain", (uint8_t *) "nickname in use\n", 16);
                return;
            }
        }
        for (size_t i = 0; i < MAX_PARTICIPANTS; i++) {
            if (participants[i].id[0] == '\0') {
                p = &participants[i];
                snprintf(p->id, sizeof(p->id), "%s", req->client_id);
                snprintf(p->user, sizeof(p->user), "%s", req->user);
                p->last_seen = time(NULL);
                presence_event(p->user, "joined");
                reply(conn_io, req->stream_id, "201", "text/plain", (uint8_t *) "joined\n", 7);
                return;
            }
        }
        reply(conn_io, req->stream_id, "503", "text/plain", (uint8_t *) "room full\n", 10);
        return;
    }
    if (req->blob) {
        // 받은 바이트가 Content-Length와 정확히 같을 때만 임시 파일을 확정한다.
        if (req->failed || req->received_size != req->expected_size) {
            const char *message = "upload failed\n";
            reply(conn_io, req->stream_id, req->disk_error ? "507" : "400",
                  "text/plain", (const uint8_t *) message, strlen(message));
            return;
        }
        char final_path[PATH_MAX];
        char name_path[PATH_MAX];
        char *id_copy = malloc(33);
        if (id_copy == NULL ||
            snprintf(final_path, sizeof(final_path), "%s/%s", data_dir, req->file_id) >=
                (int) sizeof(final_path)) {
            free(id_copy);
            reply(conn_io, req->stream_id, "507", "text/plain", (uint8_t *) "storage error\n", 14);
            return;
        }
        if (close(req->file_fd) != 0) {
            free(id_copy);
            req->file_fd = -1;
            reply(conn_io, req->stream_id, "507", "text/plain", (uint8_t *) "storage error\n", 14);
            return;
        }
        req->file_fd = -1;
        if (req->file_name_hex[0]) {
            // 파일 이름은 ID.name에 별도로 기록해 서버 재시작 뒤에도 보존한다.
            // 메타데이터 쓰기가 실패하면 업로드 성공으로 보고하지 않는다.
            if (snprintf(name_path, sizeof(name_path), "%s/%s.name", data_dir,
                         req->file_id) >= (int) sizeof(name_path)) {
                free(id_copy);
                reply(conn_io, req->stream_id, "507", "text/plain", (uint8_t *) "storage error\n", 14);
                return;
            }
            int name_fd = open(name_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            size_t length = strlen(req->file_name_hex);
            size_t written = 0;
            if (name_fd >= 0) {
                while (written < length) {
                    ssize_t n = write(name_fd, req->file_name_hex + written, length - written);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    written += (size_t) n;
                }
            }
            int close_result = name_fd >= 0 ? close(name_fd) : -1;
            if (written != length || close_result != 0) {
                if (name_fd >= 0) unlink(name_path);
                free(id_copy);
                reply(conn_io, req->stream_id, "507", "text/plain", (uint8_t *) "storage error\n", 14);
                return;
            }
        }
        if (link(req->temp_path, final_path) != 0) {
            if (req->file_name_hex[0]) unlink(name_path);
            free(id_copy);
            reply(conn_io, req->stream_id, "507", "text/plain", (uint8_t *) "storage error\n", 14);
            return;
        }
        unlink(req->temp_path);
        // 디스크 파일은 남기고, 목록에 표시할 ID·크기·이름만 최근 이벤트에 추가한다.
        req->temp_path[0] = '\0';
        memcpy(id_copy, req->file_id, 33);
        struct item *it = new_item();
        snprintf(it->kind, sizeof(it->kind), "file");
        snprintf(it->user, sizeof(it->user), "%s", req->user);
        it->body = (uint8_t *) id_copy;
        it->body_len = 32;
        it->file_size = req->received_size;
        if (req->file_name_hex[0])
            h3_file_name_decode(req->file_name_hex, strlen(req->file_name_hex),
                                it->file_name);
        char response[40];
        int n = snprintf(response, sizeof(response), "id %s\n", req->file_id);
        reply(conn_io, req->stream_id, "201", "text/plain", (uint8_t *) response, (size_t) n);
        return;
    }
    if (req->too_large) {
        reply(conn_io, req->stream_id, "413", "text/plain", (uint8_t *) "too large\n", 10);
        return;
    }
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/events") == 0) {
        // 채팅 클라이언트가 보낸 ID가 등록된 닉네임과 일치하면 접속 시각을 갱신한다.
        // 응답 첫 줄은 온라인 목록이고 이후 줄은 최근 채팅·파일·입퇴장 이벤트다.
        struct participant *self = find_participant(req->client_id);
        if (self != NULL && strcmp(self->user, req->user) == 0)
            self->last_seen = time(NULL);
        char output[65536];
        size_t used = (size_t) snprintf(output, sizeof(output), "online: %zu | ", online_count());
        bool first_online = true;
        for (size_t i = 0; i < MAX_PARTICIPANTS; i++) {
            if (participants[i].id[0] == '\0') continue;
            int n = snprintf(output + used, sizeof(output) - used, "%s%s",
                             first_online ? "" : ", ", participants[i].user);
            if (n < 0 || (size_t) n >= sizeof(output) - used) break;
            used += (size_t) n;
            first_online = false;
        }
        output[used++] = '\n';
        for (size_t i = 0; i < item_count; i++) {
            struct item *it = &items[i];
            int n = snprintf(output + used, sizeof(output) - used, "%d | %s | %s | ",
                             it->id, it->user, it->kind);
            if (n < 0 || (size_t) n >= sizeof(output) - used) break;
            used += (size_t) n;
            if (strcmp(it->kind, "text") == 0) {
                for (size_t j = 0; j < it->body_len && used + 2 < sizeof(output); j++) {
                    char c = (char) it->body[j];
                    output[used++] = (c == '\n' || c == '\r') ? ' ' : c;
                }
            } else if (strcmp(it->kind, "file") == 0) {
                n = snprintf(output + used, sizeof(output) - used,
                             "download: /blob/%s (%" PRIu64 " bytes)%s%s",
                             (char *) it->body, it->file_size,
                             it->file_name[0] ? " name: " : "", it->file_name);
                if (n < 0 || (size_t) n >= sizeof(output) - used) break;
                used += (size_t) n;
            } else if (strcmp(it->kind, "photo") == 0 || strcmp(it->kind, "voice") == 0) {
                n = snprintf(output + used, sizeof(output) - used, "download: /file/%d", it->id);
                if (n < 0 || (size_t) n >= sizeof(output) - used) break;
                used += (size_t) n;
            }
            if (used + 1 >= sizeof(output)) break;
            output[used++] = '\n';
        }
        reply(conn_io, req->stream_id, "200", "text/plain; charset=utf-8",
              (uint8_t *) output, used);
        return;
    }
    int file_id;
    int consumed = 0;
    if (strcmp(req->method, "GET") == 0 &&
        strncmp(req->path, "/blob/", 6) == 0 && valid_file_id(req->path + 6)) {
        // 일반 파일은 서버를 재시작해도 ID로 받을 수 있다.
        reply_file(conn_io, req->stream_id, req->path + 6);
        return;
    }
    if (strcmp(req->method, "GET") == 0 &&
        sscanf(req->path, "/file/%d%n", &file_id, &consumed) == 1 &&
        file_id > 0 && req->path[consumed] == '\0') {
        // 작은 사진·음성은 메모리 이벤트에 있으므로 서버 재시작 후에는 사라진다.
        for (size_t i = 0; i < item_count; i++) {
            if (items[i].id == file_id &&
                (strcmp(items[i].kind, "photo") == 0 || strcmp(items[i].kind, "voice") == 0)) {
                reply(conn_io, req->stream_id, "200", items[i].content_type,
                      items[i].body, items[i].body_len);
                return;
            }
        }
        reply(conn_io, req->stream_id, "404", "text/plain", (uint8_t *) "not found\n", 10);
        return;
    }
    bool text = strcmp(req->path, "/message") == 0;
    bool photo = strcmp(req->path, "/photo") == 0;
    bool voice = strcmp(req->path, "/voice") == 0;
    if (strcmp(req->method, "POST") != 0 || !(text || photo || voice)) {
        reply(conn_io, req->stream_id, "404", "text/plain", (uint8_t *) "not found\n", 10);
        return;
    }
    if (!valid_user(req->user) || req->body_len == 0 ||
        (text && req->body_len > 1024) ||
        (photo && strcmp(req->content_type, "image/jpeg") != 0 && strcmp(req->content_type, "image/png") != 0) ||
        (voice && strcmp(req->content_type, "audio/ogg") != 0 && strcmp(req->content_type, "audio/wav") != 0)) {
        reply(conn_io, req->stream_id, "400", "text/plain", (uint8_t *) "bad request\n", 12);
        return;
    }
    // 텍스트·작은 미디어는 최근 100개 기록 안에 본문을 보관한다.
    struct item *it = new_item();
    snprintf(it->kind, sizeof(it->kind), "%s", text ? "text" : (photo ? "photo" : "voice"));
    snprintf(it->user, sizeof(it->user), "%s", req->user);
    snprintf(it->content_type, sizeof(it->content_type), "%s", req->content_type);
    it->body = req->body;
    it->body_len = req->body_len;
    req->body = NULL;
    char response[32];
    int n = snprintf(response, sizeof(response), "id %d\n", it->id);
    reply(conn_io, req->stream_id, "201", "text/plain", (uint8_t *) response, (size_t) n);
}

static void recv_cb(EV_P_ ev_io *w, int revents) {
    // libev가 UDP 읽기 가능 상태를 알리면 모든 데이터그램을 처리한다.
    // 새 연결이면 QUIC 버전·Retry를 확인하고, 기존 연결이면 CID로 상태를 찾는다.
    (void) w;
    (void) revents;
    struct conn_io *tmp, *conn_io = NULL;

    static uint8_t buf[65535];
    static uint8_t out[MAX_DATAGRAM_SIZE];

    while (1) {
        // 비차단 UDP 소켓에 쌓인 데이터그램을 모두 읽는다.
        struct sockaddr_storage peer_addr;
        socklen_t peer_addr_len = sizeof(peer_addr);
        memset(&peer_addr, 0, peer_addr_len);

        ssize_t read = recvfrom(conns->sock, buf, sizeof(buf), 0,
                                (struct sockaddr *) &peer_addr,
                                &peer_addr_len);

        if (read < 0) {
            if ((errno == EWOULDBLOCK) || (errno == EAGAIN)) {
                break;
            }

            perror("failed to read");
            return;
        }

        uint8_t type;
        uint32_t version;

        uint8_t scid[QUICHE_MAX_CONN_ID_LEN];
        size_t scid_len = sizeof(scid);

        uint8_t dcid[QUICHE_MAX_CONN_ID_LEN];
        size_t dcid_len = sizeof(dcid);

        uint8_t odcid[QUICHE_MAX_CONN_ID_LEN];
        size_t odcid_len = sizeof(odcid);

        uint8_t token[MAX_TOKEN_LEN];
        size_t token_len = sizeof(token);

        int rc = quiche_header_info(buf, read, LOCAL_CONN_ID_LEN, &version,
                                    &type, scid, &scid_len, dcid, &dcid_len,
                                    token, &token_len);
        if (rc < 0) {
            fprintf(stderr, "failed to parse header: %d\n", rc);
            continue;
        }

        // QUIC 목적지 연결 ID로 기존 클라이언트 연결을 찾는다.
        HASH_FIND(hh, conns->h, dcid, dcid_len, conn_io);

        if (conn_io == NULL) {
            // 새 연결은 버전 협상과 Retry 주소 검증을 거친 뒤 생성한다.
            if (!quiche_version_is_supported(version)) {

                ssize_t written = quiche_negotiate_version(scid, scid_len,
                                                           dcid, dcid_len,
                                                           out, sizeof(out));

                if (written < 0) {
                    fprintf(stderr, "failed to create vneg packet: %zd\n",
                            written);
                    continue;
                }

                ssize_t sent = sendto(conns->sock, out, written, 0,
                                      (struct sockaddr *) &peer_addr,
                                      peer_addr_len);
                if (sent != written) {
                    perror("failed to send");
                    continue;
                }

                continue;
            }

            if (token_len == 0) {

                mint_token(dcid, dcid_len, &peer_addr, peer_addr_len,
                           token, &token_len);

                uint8_t new_cid[LOCAL_CONN_ID_LEN];

                if (gen_cid(new_cid, LOCAL_CONN_ID_LEN) == NULL) {
                    continue;
                }

                ssize_t written = quiche_retry(scid, scid_len,
                                               dcid, dcid_len,
                                               new_cid, LOCAL_CONN_ID_LEN,
                                               token, token_len,
                                               version, out, sizeof(out));

                if (written < 0) {
                    fprintf(stderr, "failed to create retry packet: %zd\n",
                            written);
                    continue;
                }

                ssize_t sent = sendto(conns->sock, out, written, 0,
                                      (struct sockaddr *) &peer_addr,
                                      peer_addr_len);
                if (sent != written) {
                    perror("failed to send");
                    continue;
                }

                continue;
            }


            if (!validate_token(token, token_len, &peer_addr, peer_addr_len,
                               odcid, &odcid_len)) {
                fprintf(stderr, "invalid address validation token\n");
                continue;
            }

            conn_io = create_conn(dcid, dcid_len, odcid, odcid_len,
                                  conns->local_addr, conns->local_addr_len,
                                  &peer_addr, peer_addr_len);

            if (conn_io == NULL) {
                continue;
            }
        }

        quiche_recv_info recv_info = {
            (struct sockaddr *)&peer_addr,
            peer_addr_len,

            conns->local_addr,
            conns->local_addr_len,
        };

        // UDP 바이트를 quiche에 넘겨 복호화·ACK·재전송 상태를 갱신한다.
        ssize_t done = quiche_conn_recv(conn_io->conn, buf, read, &recv_info);

        if (done < 0) {
            fprintf(stderr, "failed to process packet: %zd\n", done);
            continue;
        }


        if (quiche_conn_is_established(conn_io->conn)) {
            // QUIC 연결 후에는 각 HTTP/3 스트림의 HEADERS/DATA/FINISHED를 처리한다.
            quiche_h3_event *ev;

            if (conn_io->http3 == NULL) {
                conn_io->http3 = quiche_h3_conn_new_with_transport(conn_io->conn,
                                                                   http3_config);
                if (conn_io->http3 == NULL) {
                    fprintf(stderr, "failed to create HTTP/3 connection\n");
                    continue;
                }
            }

            while (1) {
                int64_t s = quiche_h3_conn_poll(conn_io->http3,
                                                conn_io->conn,
                                                &ev);

                if (s < 0) {
                    break;
                }

                switch (quiche_h3_event_type(ev)) {
                    case QUICHE_H3_EVENT_HEADERS: {
                        // HTTP/3 스트림 하나가 요청 하나다. 큰 파일이면 헤더 시점에
                        // 임시 파일을 열어 DATA 이벤트가 즉시 디스크로 이어지게 한다.
                        if (find_request(conn_io, s) != NULL) break;
                        struct request *req = calloc(1, sizeof(*req));
                        if (req == NULL) break;
                        req->file_fd = -1;
                        req->stream_id = s;
                        req->next = conn_io->requests;
                        conn_io->requests = req;
                        quiche_h3_event_for_each_header(ev, for_each_header, req);
                        if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/blob") == 0)
                            open_blob_request(req);
                        break;
                    }

                    case QUICHE_H3_EVENT_DATA: {
                        // /blob는 매 DATA 조각을 디스크에 쓴다. 다른 요청만 128KiB
                        // 상한 안에서 메모리에 모아 대용량 파일이 RAM을 채우지 않게 한다.
                        struct request *req = find_request(conn_io, s);
                        if (req == NULL) break;
                        uint8_t chunk[4096];
                        ssize_t n;
                        while ((n = quiche_h3_recv_body(conn_io->http3, conn_io->conn,
                                                         s, chunk, sizeof(chunk))) > 0) {
                            if (req->blob) {
                                if (req->failed) continue;
                                if ((uint64_t) n > req->expected_size - req->received_size) {
                                    req->failed = true;
                                    continue;
                                }
                                size_t written = 0;
                                while (written < (size_t) n) {
                                    ssize_t count = write(req->file_fd, chunk + written,
                                                          (size_t) n - written);
                                    if (count < 0 && errno == EINTR) continue;
                                    if (count <= 0) {
                                        req->failed = true;
                                        req->disk_error = true;
                                        break;
                                    }
                                    written += (size_t) count;
                                }
                                req->received_size += written;
                                continue;
                            }
                            if (req->too_large) continue;
                            if (req->body_len + (size_t) n > MAX_BODY) {
                                req->too_large = true;
                                free(req->body);
                                req->body = NULL;
                                req->body_len = 0;
                                continue;
                            }
                            uint8_t *next = realloc(req->body, req->body_len + (size_t) n);
                            if (next == NULL) {
                                req->too_large = true;
                                free(req->body);
                                req->body = NULL;
                                req->body_len = 0;
                                continue;
                            }
                            req->body = next;
                            memcpy(req->body + req->body_len, chunk, (size_t) n);
                            req->body_len += (size_t) n;
                        }
                        break;
                    }

                    case QUICHE_H3_EVENT_FINISHED: {
                        // 요청 본문이 끝나야 파일 크기 확인·메시지 등록·HTTP 응답을 한다.
                        struct request *req = find_request(conn_io, s);
                        if (req != NULL) {
                            handle_request(conn_io, req);
                            remove_request(conn_io, s);
                        }
                        break;
                    }

                    case QUICHE_H3_EVENT_RESET:
                        // 상대가 취소한 스트림의 .part 파일도 remove_request가 정리한다.
                        remove_request(conn_io, s);
                        break;

                    case QUICHE_H3_EVENT_PRIORITY_UPDATE:
                        break;

                    case QUICHE_H3_EVENT_GOAWAY: {
                        break;
                    }
                }

                quiche_h3_event_free(ev);
            }
            send_pending_responses(conn_io);
        }
    }

    HASH_ITER(hh, conns->h, conn_io, tmp) {
        // 처리 중 생긴 ACK·응답 패킷을 보내고 닫힌 연결의 요청·응답 버퍼를 해제한다.
        flush_egress(loop, conn_io);

        if (quiche_conn_is_closed(conn_io->conn)) {
            quiche_stats stats;
            quiche_path_stats path_stats;

            quiche_conn_stats(conn_io->conn, &stats);
            quiche_conn_path_stats(conn_io->conn, 0, &path_stats);

            fprintf(stderr, "connection closed, recv=%zu sent=%zu lost=%zu rtt=%" PRIu64 "ns cwnd=%zu\n",
                    stats.recv, stats.sent, stats.lost, path_stats.rtt, path_stats.cwnd);

            HASH_DELETE(hh, conns->h, conn_io);

            ev_timer_stop(loop, &conn_io->timer);

            while (conn_io->requests != NULL)
                remove_request(conn_io, conn_io->requests->stream_id);
            while (conn_io->responses != NULL) {
                struct response *r = conn_io->responses;
                conn_io->responses = r->next;
                if (r->file_fd >= 0) close(r->file_fd);
                free(r->body);
                free(r);
            }
            quiche_h3_conn_free(conn_io->http3);
            quiche_conn_free(conn_io->conn);
            free(conn_io);
        }
    }
}

static void timeout_cb(EV_P_ ev_timer *w, int revents) {
    (void) revents;
    struct conn_io *conn_io = w->data;
    // QUIC 손실 감지·재전송 타이머가 만료되면 새 송신 패킷을 만든다.
    quiche_conn_on_timeout(conn_io->conn);
    if (conn_io->http3 != NULL) send_pending_responses(conn_io);


    flush_egress(loop, conn_io);

    if (quiche_conn_is_closed(conn_io->conn)) {
        quiche_stats stats;
        quiche_path_stats path_stats;

        quiche_conn_stats(conn_io->conn, &stats);
        quiche_conn_path_stats(conn_io->conn, 0, &path_stats);

        fprintf(stderr, "connection closed, recv=%zu sent=%zu lost=%zu rtt=%" PRIu64 "ns cwnd=%zu\n",
                stats.recv, stats.sent, stats.lost, path_stats.rtt, path_stats.cwnd);

        HASH_DELETE(hh, conns->h, conn_io);

        ev_timer_stop(loop, &conn_io->timer);
        while (conn_io->requests != NULL)
            remove_request(conn_io, conn_io->requests->stream_id);
        while (conn_io->responses != NULL) {
            struct response *r = conn_io->responses;
            conn_io->responses = r->next;
            if (r->file_fd >= 0) close(r->file_fd);
            free(r->body);
            free(r);
        }
        quiche_h3_conn_free(conn_io->http3);
        quiche_conn_free(conn_io->conn);
        free(conn_io);

        return;
    }
}

int main(int argc, char *argv[]) {
    // 바인딩 주소/UDP 포트와 data/ 저장소를 준비한 뒤 libev 읽기 루프를 시작한다.
    if (argc != 3) {
        fprintf(stderr, "usage: %s <bind-address> <udp-port>\n", argv[0]);
        return 2;
    }
    const char *host = argv[1];
    const char *port = argv[2];
    const char *dir = getenv("H3_DATA_DIR");
    if (dir == NULL) dir = "./data";
    if (snprintf(data_dir, sizeof(data_dir), "%s", dir) >= (int) sizeof(data_dir) ||
        (mkdir(data_dir, 0700) != 0 && errno != EEXIST)) {
        perror("cannot create file storage directory");
        return 1;
    }
    struct stat dir_stat;
    if (stat(data_dir, &dir_stat) != 0 || !S_ISDIR(dir_stat.st_mode)) {
        fprintf(stderr, "file storage path is not a directory\n");
        return 1;
    }

    const struct addrinfo hints = {
        .ai_family = PF_UNSPEC,
        .ai_socktype = SOCK_DGRAM,
        .ai_protocol = IPPROTO_UDP
    };
// getaddrinfo로 host ip와 port 정보를 얻는다. 
    struct addrinfo *local;
    if (getaddrinfo(host, port, &hints, &local) != 0) {
        perror("failed to resolve host");
        return -1;
    }

    // HTTP/3 QUIC을 사용하기 때문에 UDP로 세팅
    int sock = socket(local->ai_family, SOCK_DGRAM, 0);
    if (sock < 0) {
        perror("failed to create socket");
        return -1;
    }

    if (fcntl(sock, F_SETFL, O_NONBLOCK) != 0) {
        perror("failed to make socket non-blocking");
        return -1;
    }

    if (bind(sock, local->ai_addr, local->ai_addrlen) < 0) {
        perror("failed to connect socket");
        return -1;
    }

    config = quiche_config_new(QUICHE_PROTOCOL_VERSION);
    // TLS 인증서와 h3 ALPN, QUIC의 유휴 시간·흐름 제어·혼잡 제어를 설정한다.
    // 서버 인증서는 클라이언트가 초대 파일의 인증서와 대조한다.
    if (config == NULL) {
        fprintf(stderr, "failed to create config\n");
        return -1;
    }

    const char *cert_file = getenv("H3_CERT_FILE");
    const char *key_file = getenv("H3_KEY_FILE");
    if (quiche_config_load_cert_chain_from_pem_file(config,
            cert_file != NULL ? cert_file : "./cert.crt") != 0 ||
        quiche_config_load_priv_key_from_pem_file(config,
            key_file != NULL ? key_file : "./cert.key") != 0) {
        fprintf(stderr, "run 'make cert' before starting the server\n");
        return 1;
    }

    quiche_config_set_application_protos(config,
        (uint8_t *) QUICHE_H3_APPLICATION_PROTOCOL,
        sizeof(QUICHE_H3_APPLICATION_PROTOCOL) - 1);

    quiche_config_set_max_idle_timeout(config, 30000);
    quiche_config_set_max_recv_udp_payload_size(config, MAX_DATAGRAM_SIZE);
    quiche_config_set_max_send_udp_payload_size(config, MAX_DATAGRAM_SIZE);
    quiche_config_set_initial_max_data(config, 10000000);
    quiche_config_set_initial_max_stream_data_bidi_local(config, 1000000);
    quiche_config_set_initial_max_stream_data_bidi_remote(config, 1000000);
    quiche_config_set_initial_max_stream_data_uni(config, 1000000);
    quiche_config_set_initial_max_streams_bidi(config, 100);
    quiche_config_set_initial_max_streams_uni(config, 100);
    quiche_config_set_disable_active_migration(config, true);
    quiche_config_set_cc_algorithm(config, QUICHE_CC_RENO);

    http3_config = quiche_h3_config_new();
    if (http3_config == NULL) {
        fprintf(stderr, "failed to create HTTP/3 config\n");
        return -1;
    }

    struct connections c;
    c.sock = sock;
    c.h = NULL;
    c.local_addr = local->ai_addr;
    c.local_addr_len = local->ai_addrlen;

    conns = &c;

    ev_io watcher;

    struct ev_loop *loop = ev_default_loop(0);

    ev_io_init(&watcher, recv_cb, sock, EV_READ);
    // 이후 UDP 수신은 recv_cb, QUIC 타임아웃은 timeout_cb가 처리한다.
    ev_io_start(loop, &watcher);
    watcher.data = &c;

    ev_loop(loop, 0);

    freeaddrinfo(local);

    quiche_h3_config_free(http3_config);

    quiche_config_free(config);

    return 0;
}
