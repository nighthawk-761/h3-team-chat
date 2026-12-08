// 팀원: 김원준 (22011679) - server.c 소켓 프로그래밍 담당
// 팀원: 김성주 (22011743) - client.c 소켓 프로그래밍 담당
// Linux/WSL 클라이언트: UDP 소켓은 직접 다루고 QUIC/TLS/HTTP/3 처리는 quiche에 맡긴다.
// 요청 하나마다 새 QUIC 연결을 만들며, chat 모드는 2초마다 /events를 다시 읽는다.
// 오류 번호(errno), 파일 열기 플래그(fcntl), 정수 출력 매크로(inttypes)를 사용한다.
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
// poll은 파일 디스크립터의 준비 상태를 기다리고, signal은 자식 프로세스 종료에 사용한다.
#include <poll.h>
#include <signal.h>
// bool과 고정 폭 정수형을 사용해 요청 상태 및 네트워크 데이터 크기를 표현한다.
#include <stdbool.h>
#include <stdint.h>
// 표준 입출력, 동적 메모리 관리, 문자열 처리 함수의 선언이다.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// 소켓 주소 및 송수신 API, 파일 속성 검사, 자식 프로세스 상태 확인에 사용한다.
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
// 단조 시계, POSIX 파일/프로세스 API, DNS 주소 해석 함수를 사용한다.
#include <time.h>
#include <unistd.h>
#include <netdb.h>
// QUIC 전송 계층과 HTTP/3 처리를 제공하는 외부 라이브러리의 C API다.
#include <quiche.h>

// 파일 이름을 HTTP 헤더에 담을 수 있도록 인코딩/디코딩하는 공통 헤더다.
#include "file_name.h"

// QUIC 연결 식별자(CID)의 길이: 16바이트.
#define CID_LEN 16
// 이 구현에서 송수신 UDP 페이로드 크기로 설정하는 값: 1200바이트. IP/UDP 헤더 크기는 포함하지 않는다.
#define UDP_SIZE 1200
// 일반 파일은 16KiB 단위로 읽는다. 이 값은 UDP 패킷 크기와 별개다.
#define FILE_CHUNK 16384
// 사진·음성은 메모리에 올리는 방식이므로 최대 128KiB로 제한한다.
#define MAX_MEDIA (128 * 1024)
// 일반 파일 업로드는 최대 16GiB까지 허용한다. ULL은 64비트 이상의 부호 없는 산술에 사용한다.
#define MAX_FILE_BYTES (16ULL * 1024 * 1024 * 1024)

// HTTP 요청 하나의 송신·수신 상태다. 파일은 chunk 버퍼만 사용하므로 크기와 무관하게
// 파일 전체를 메모리에 올리지 않는다. output_created는 실패 시 부분 파일 정리에 쓴다.
struct request {
    // HTTP 메서드(GET/POST 등).
    const char *method;
    // 서버에서 처리할 URI 경로.
    const char *path;
    // 요청 본문의 MIME 타입(Content-Type).
    const char *type;
    // x-user 헤더로 전달하는 사용자 이름.
    const char *user;
    // 문자열 또는 작은 미디어처럼 메모리에 있는 요청 본문의 시작 주소.
    const uint8_t *body;
    // 메모리 본문 전체 길이(바이트).
    size_t body_len;
    // quiche가 지금까지 받아들인 메모리 본문 바이트 수.
    size_t body_sent;
    // 일반 파일 업로드에 사용하는 입력 스트림. NULL이면 메모리 본문을 사용한다.
    FILE *upload;
    // 파일 이름을 16진수 문자열로 저장하는 버퍼. 마지막 1바이트는 널 종료 문자용이다.
    char file_name_hex[H3_FILE_NAME_HEX_MAX + 1];
    // 업로드 대상 파일의 전체 크기.
    uint64_t upload_size;
    // quiche에 전달 완료된 파일 바이트 수. 서버의 수신 확인량과는 다르다.
    uint64_t upload_sent;
    // 파일 전체 대신 현재 전송할 일부만 저장하는 고정 크기 버퍼.
    uint8_t chunk[FILE_CHUNK];
    // 현재 청크에서 실제로 읽은 바이트 수.
    size_t chunk_len;
    // 현재 청크 중 quiche가 받아들인 바이트 수.
    size_t chunk_sent;
    // 다운로드 파일을 저장할 경로.
    const char *output_path;
    // 응답 헤더에서 얻은 원본 파일명 저장 버퍼.
    char suggested_name[H3_FILE_NAME_MAX + 1];
    // 서버가 제공한 이름으로 자동 저장할지 여부.
    bool auto_name;
    // 다운로드 데이터를 기록할 파일 스트림.
    FILE *output;
    // 파일 저장이 아닌 일반 응답을 기록할 스트림(stdout 또는 메모리 스트림).
    FILE *display;
    // 지금까지 받은 응답 본문 바이트 수.
    uint64_t received;
    // Content-Length 헤더에 명시된 응답 본문 길이.
    uint64_t expected;
    // 유효한 Content-Length를 읽었는지 여부. 길이 0도 유효할 수 있다.
    bool have_length;
    // 이번 요청에서 새 파일을 생성했는지 여부.
    bool output_created;
    // 요청 스트림의 송신 방향 FIN 처리 완료 여부.
    bool fin_sent;
    // HTTP/3 응답 스트림 종료 이벤트 수신 여부.
    bool finished;
    // 헤더, 데이터 처리 또는 스트림 오류 여부.
    bool failed;
    // 파일 전송 진행률 출력 여부.
    bool progress;
    // 서버가 반환한 HTTP 상태 코드.
    int status;
    // 이 요청에 할당된 QUIC/HTTP/3 스트림 ID.
    int64_t stream;
    // 전송 시간 측정 시작 시각(단조 시계 기준).
    double started;
    // 마지막 진행률 출력 시각.
    double last_progress;
};

// UDP 주소와 quiche 객체를 한 요청 동안 묶어 관리한다.
struct connection {
    // 운영체제 UDP 소켓의 파일 디스크립터. -1은 미생성 상태다.
    int fd;
    // DNS 해석 및 QUIC 서버 이름 지정에 사용하는 호스트 문자열.
    const char *host;
    // IPv4/IPv6를 모두 담을 수 있는 로컬 소켓 주소.
    struct sockaddr_storage local;
    // 실제 로컬 주소 구조체의 길이.
    socklen_t local_len;
    // 통신할 서버의 소켓 주소.
    struct sockaddr_storage peer;
    // 실제 서버 주소 구조체의 길이.
    socklen_t peer_len;
    // 인증서, ALPN, 전송 한도 등을 설정한 QUIC 설정 객체.
    quiche_config *config;
    // 핸드셰이크, 암호화, 패킷 및 스트림 상태를 관리하는 QUIC 객체.
    quiche_conn *quic;
    // QUIC 위에서 HTTP/3 프레임과 요청·응답을 처리하는 객체.
    quiche_h3_conn *h3;
};

// 대화형 채팅 모드에서 로컬 UDP 포트를 재사용할지 제어한다.
static bool chat_session = false;
// 채팅 중 최초 연결에서 선택된 UDP 포트(네트워크 바이트 순서). 0은 아직 미지정이다.
static uint16_t chat_port = 0;

// 시스템 시각 변경의 영향을 받지 않는 CLOCK_MONOTONIC으로 경과 시간을 측정한다.
static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    // 초와 나노초를 합쳐 소수점 이하까지 표현하는 초 단위 실수로 변환한다.
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static void show_progress(struct request *req, bool upload, bool final) {
    // 매 패킷마다 출력하지 않고 0.2초 간격으로 갱신해 터미널 출력량을 제한한다.
    if (!req->progress) return;
    double now = now_seconds();
    if (!final && now - req->last_progress < 0.2) return;
    req->last_progress = now;
    // 업로드는 quiche가 수락한 본문 양, 다운로드는 실제 응답 본문 기록량을 기준으로 한다.
    uint64_t done = upload ? req->upload_sent : req->received;
    uint64_t total = upload ? req->upload_size : req->expected;
    if (!final && done == total) return;
    // 전체 경과 시간에 대한 평균 속도이며, 1048576(2^20)으로 나누어 MiB/s로 표시한다.
    double elapsed = now - req->started;
    double speed = elapsed > 0 ? (double) done / elapsed / 1048576.0 : 0;
    // 캐리지 리턴(\r)으로 같은 터미널 줄을 갱신하고 완료 시 줄바꿈한다.
    fprintf(stderr, "\r%s: %" PRIu64 "/%" PRIu64 " bytes (%.1f%%), %.2f MiB/s%s",
            upload ? "upload" : "download", done, total,
            total ? 100.0 * (double) done / (double) total : 100.0, speed,
            final ? "\n" : "");
    fflush(stderr);
}

// 서버 주소를 해석하고 통신 가능한 UDP 소켓을 준비한다. 성공 0, 실패 -1을 반환한다.
static int open_udp(struct connection *c, const char *port) {
    // MagicDNS 이름을 UDP 주소로 바꾸고 소켓을 서버 주소에 connect()한다.
    // UDP connect는 TCP 연결이 아니라 기본 송신 대상과 수신 가능한 상대를 고정한다.
    // AF_UNSPEC으로 IPv4와 IPv6를 모두 허용하고, SOCK_DGRAM/IPPROTO_UDP로 UDP만 요청한다.
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM,
                             .ai_protocol = IPPROTO_UDP};
    struct addrinfo *list = NULL;
    // 호스트 이름과 서비스 포트를 실제 소켓 주소 후보 목록으로 변환한다.
    int code = getaddrinfo(c->host, port, &hints, &list);
    if (code != 0) {
        fprintf(stderr, "resolve %s: %s\n", c->host, gai_strerror(code));
        return -1;
    }
    // 주소 후보마다 새 소켓을 만들어 성공할 때까지 시도한다.
    c->fd = -1;
    for (struct addrinfo *p = list; p != NULL; p = p->ai_next) {
        int fd = socket(p->ai_family, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0) continue;
        if (chat_session && chat_port != 0) {
            // WSL 중계가 주기적인 새 QUIC 연결을 같은 클라이언트로 인식하게 UDP 포트를 재사용한다.
            // 주소 전체를 0으로 초기화하므로 별도 IP 지정 없이 와일드카드 주소에 바인딩한다.
            struct sockaddr_storage local = {0};
            socklen_t local_len;
            if (p->ai_family == AF_INET) {
                struct sockaddr_in *addr = (struct sockaddr_in *) &local;
                addr->sin_family = AF_INET;
                // 기존 포트 값은 getsockname에서 얻은 네트워크 바이트 순서이므로 그대로 사용한다.
                addr->sin_port = chat_port;
                local_len = sizeof(*addr);
            } else if (p->ai_family == AF_INET6) {
                struct sockaddr_in6 *addr = (struct sockaddr_in6 *) &local;
                addr->sin6_family = AF_INET6;
                addr->sin6_port = chat_port;
                local_len = sizeof(*addr);
            } else { close(fd); continue; }
            // bind 실패 시 현재 후보를 포기하고 다음 주소를 시도한다.
            if (bind(fd, (struct sockaddr *) &local, local_len) != 0) {
                close(fd);
                continue;
            }
        }
        // connect 후 getsockname으로 실제 로컬 주소를 얻어 QUIC의 경로 정보에 넣는다.
        // UDP connect 자체는 핸드셰이크를 하지 않는다. 커널에 기본 상대를 등록한다.
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            c->fd = fd;
            // getaddrinfo 목록 해제 이후에도 주소가 남도록 연결 구조체에 복사한다.
            memcpy(&c->peer, p->ai_addr, p->ai_addrlen);
            c->peer_len = p->ai_addrlen;
            c->local_len = sizeof(c->local);
            // 라우팅에 의해 선택된 로컬 IP 및 포트를 얻는다. 최초 채팅 연결의 포트를 기록한다.
            if (getsockname(fd, (struct sockaddr *) &c->local, &c->local_len) == 0) {
                if (chat_session && chat_port == 0)
                    chat_port = p->ai_family == AF_INET ?
                        ((struct sockaddr_in *) &c->local)->sin_port :
                        ((struct sockaddr_in6 *) &c->local)->sin6_port;
                break;
            }
            // 로컬 주소 조회에 실패한 소켓은 닫고 미생성 상태로 되돌린다.
            close(fd);
            c->fd = -1;
        } else {
            close(fd);
        }
    }
    // getaddrinfo가 할당한 주소 목록은 성공 여부에 관계없이 해제한다.
    freeaddrinfo(list);
    if (c->fd < 0) perror("UDP connect");
    return c->fd < 0 ? -1 : 0;
}

// UDP 소켓 준비 후 QUIC 연결 객체를 만든다. 실제 핸드셰이크 패킷은 이후 이벤트 루프에서 송수신한다.
static int make_connection(struct connection *c, const char *port) {
    // 초대 파일의 공개 인증서를 신뢰 기준으로 로드하고 서버 인증서를 검증한다.
    // 임의의 자체 서명 인증서를 받아들이지 않기 때문에 초대 파일을 잘못 바꾸면 실패한다.
    if (open_udp(c, port) != 0) return -1;
    // quiche가 지원하는 QUIC 프로토콜 버전으로 설정 객체를 생성한다.
    c->config = quiche_config_new(QUICHE_PROTOCOL_VERSION);
    if (!c->config) return -1;
    // TLS ALPN에 HTTP/3 프로토콜을 등록해 서버와 사용할 응용 프로토콜을 협상한다.
    if (quiche_config_set_application_protos(c->config,
            (const uint8_t *) QUICHE_H3_APPLICATION_PROTOCOL,
            sizeof(QUICHE_H3_APPLICATION_PROTOCOL) - 1) != 0) return -1;
    // 환경변수로 인증서 경로를 지정할 수 있고, 없으면 현재 디렉터리의 cert.crt를 사용한다.
    const char *cert = getenv("H3_CERT_FILE");
    if (quiche_config_load_verify_locations_from_file(c->config,
            cert ? cert : "./cert.crt") != 0) {
        fprintf(stderr, "server certificate could not be loaded\n");
        return -1;
    }
    // 서버 인증서 검증을 활성화한다. 인증서 검증을 끄지 않는다.
    quiche_config_verify_peer(c->config, true);
    // 로컬에서 제시하는 QUIC 유휴 타임아웃은 30000ms(30초)다.
    quiche_config_set_max_idle_timeout(c->config, 30000);
    // UDP 페이로드 송신/수신 크기 제한을 설정한다.
    quiche_config_set_max_recv_udp_payload_size(c->config, UDP_SIZE);
    quiche_config_set_max_send_udp_payload_size(c->config, UDP_SIZE);
    // 연결 전체 수신 흐름 제어의 초기 허용량을 10000000바이트로 설정한다.
    quiche_config_set_initial_max_data(c->config, 10000000);
    // 로컬/원격에서 시작한 양방향 스트림과 단방향 스트림 각각의 초기 수신 한도를 설정한다.
    quiche_config_set_initial_max_stream_data_bidi_local(c->config, 1000000);
    quiche_config_set_initial_max_stream_data_bidi_remote(c->config, 1000000);
    quiche_config_set_initial_max_stream_data_uni(c->config, 1000000);
    // 상대가 열 수 있는 양방향 및 단방향 스트림 수의 초기 한도를 각각 100개로 설정한다.
    quiche_config_set_initial_max_streams_bidi(c->config, 100);
    quiche_config_set_initial_max_streams_uni(c->config, 100);
    // 능동적 연결 경로 이동을 비활성화하도록 전송 매개변수를 설정한다.
    quiche_config_set_disable_active_migration(c->config, true);
    // SSLKEYLOGFILE이 설정되어 있으면 디버깅용 TLS 키 로깅을 활성화한다. 키 로그는 민감하다.
    if (getenv("SSLKEYLOGFILE")) quiche_config_log_keys(c->config);

    // QUIC 연결 ID는 서버가 여러 클라이언트의 UDP 패킷을 구분할 때 사용한다.
    // 운영체제 난수로 16바이트의 로컬 연결 ID를 만든다.
    uint8_t cid[CID_LEN];
    int random_fd = open("/dev/urandom", O_RDONLY);
    // 난수 읽기가 실패하거나 필요한 길이와 다르면 연결을 생성하지 않는다.
    if (random_fd < 0 || read(random_fd, cid, sizeof(cid)) != sizeof(cid)) {
        perror("connection ID random source");
        if (random_fd >= 0) close(random_fd);
        return -1;
    }
    close(random_fd);
    // 서버 이름, 로컬/원격 주소, CID, 설정을 넘겨 클라이언트 QUIC 객체를 초기화한다.
    c->quic = quiche_connect(c->host, cid, sizeof(cid),
                             (struct sockaddr *) &c->local, c->local_len,
                             (struct sockaddr *) &c->peer, c->peer_len, c->config);
    if (!c->quic) fprintf(stderr, "could not create QUIC connection\n");
    return c->quic ? 0 : -1;
}

// quiche의 송신 대기 패킷을 모두 꺼내 운영체제 UDP 소켓으로 전송한다.
static int flush_packets(struct connection *c) {
    // quiche가 암호화·패킷화한 바이트를 꺼내 실제 UDP send()로 전송한다.
    uint8_t packet[UDP_SIZE];
    quiche_send_info info;
    for (;;) {
        // QUIC 패킷의 바이트열을 얻는다. 암호화 및 프레임 구성은 quiche가 수행한다.
        ssize_t n = quiche_conn_send(c->quic, packet, sizeof(packet), &info);
        // QUICHE_ERR_DONE은 현재 더 꺼낼 패킷이 없다는 의미로 정상 종료한다.
        if (n == QUICHE_ERR_DONE) return 0;
        if (n < 0) { fprintf(stderr, "QUIC packet error: %zd\n", n); return -1; }
        ssize_t sent;
        // 시그널로 send가 중단(EINTR)되면 다시 호출한다. UDP는 데이터그램 단위로 보낸다.
        do { sent = send(c->fd, packet, (size_t) n, 0); } while (sent < 0 && errno == EINTR);
        if (sent != n) { perror("UDP send"); return -1; }
    }
}

// 소켓에 대기 중인 데이터그램을 가능한 만큼 읽어 QUIC 연결에 공급한다.
static int receive_packets(struct connection *c) {
    // 소켓에 쌓인 UDP 데이터그램을 읽어 quiche의 ACK·복호화·손실 상태에 반영한다.
    uint8_t packet[65535];
    for (;;) {
        // MSG_DONTWAIT는 이 recv 호출만 비차단으로 실행해 수신 큐가 비었을 때 멈추지 않도록 한다.
        ssize_t n = recv(c->fd, packet, sizeof(packet), MSG_DONTWAIT);
        // EINTR은 재시도하고 EAGAIN/EWOULDBLOCK은 현재 읽을 데이터가 없으므로 정상 반환한다.
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n < 0) { perror("UDP recv"); return -1; }
        // quiche에 UDP 패킷의 출발지와 도착지 주소 정보를 전달한다.
        quiche_recv_info info = {
            (struct sockaddr *) &c->peer, c->peer_len,
            (struct sockaddr *) &c->local, c->local_len,
        };
        // quiche는 수신 패킷을 해석하며 복호화, ACK 처리, 스트림 데이터 복원 등을 수행한다.
        ssize_t accepted = quiche_conn_recv(c->quic, packet, (size_t) n, &info);
        if (accepted < 0) {
            fprintf(stderr, "QUIC packet rejected: %zd\n", accepted);
            // 손상된 데이터그램 하나 때문에 정상 QUIC 연결 전체를 끊지 않는다.
        }
    }
}

static int response_header(uint8_t *name, size_t name_len, uint8_t *value,
                           size_t value_len, void *arg) {
    // 서버 응답에서 상태 코드와 Content-Length를 추출한다.
    // 이름을 자동 지정할 때만 x-file-name을 복호화하며 안전하지 않은 이름은 버린다.
    // 콜백의 사용자 인자를 현재 요청 구조체로 해석하여 파싱 결과를 저장한다.
    struct request *req = arg;
    // HTTP/3의 :status 의사 헤더인지 확인하고 값이 세 자리 ASCII 숫자인지 검사한다.
    if (name_len == 7 && memcmp(name, ":status", 7) == 0 && value_len == 3 &&
        value[0] >= '0' && value[0] <= '9' &&
        value[1] >= '0' && value[1] <= '9' && value[2] >= '0' && value[2] <= '9') {
        // 문자 숫자를 정수로 변환한다(예: 200).
        req->status = (value[0] - '0') * 100 + (value[1] - '0') * 10 + value[2] - '0';
    // Content-Length는 널 종료가 보장되지 않는 바이트 배열이므로 길이를 기준으로 처리한다.
    } else if (name_len == 14 && memcmp(name, "content-length", 14) == 0 &&
               value_len > 0 && value_len < 21) {
        uint64_t parsed = 0;
        // 각 문자가 숫자인지, 10을 곱하고 다음 자릿수를 더할 때 uint64_t 범위를 넘는지 검사한다.
        for (size_t i = 0; i < value_len; i++) {
            if (value[i] < '0' || value[i] > '9' ||
                parsed > (UINT64_MAX - (value[i] - '0')) / 10) return -1;
            parsed = parsed * 10 + (value[i] - '0');
        }
        // 본문의 예상 길이와 헤더 존재 여부를 각각 기록한다.
        req->expected = parsed;
        req->have_length = true;
    // 자동 파일명 사용 시에만 프로젝트 전용 x-file-name 헤더를 처리한다.
    } else if (req->auto_name && name_len == 11 &&
               memcmp(name, "x-file-name", 11) == 0 &&
               value_len <= H3_FILE_NAME_HEX_MAX) {
        // 16진수 표현을 파일 이름으로 디코딩하는 공통 함수를 호출한다. 암호 복호화와는 다르다.
        h3_file_name_decode((const char *) value, value_len, req->suggested_name);
    }
    return 0;
}

static int start_request(struct connection *c, struct request *req) {
    // QUIC 핸드셰이크 후 h3 ALPN을 확인하고 HTTP/3 스트림을 연다.
    // 파일 이름은 헤더에 16진수로 넣어 한글 이름과 공백을 손실 없이 전달한다.
    // TLS 핸드셰이크에서 실제로 선택된 ALPN 값을 확인한다.
    const uint8_t *alpn;
    size_t alpn_len;
    quiche_conn_application_proto(c->quic, &alpn, &alpn_len);
    if (alpn_len != 2 || memcmp(alpn, "h3", 2) != 0) {
        fprintf(stderr, "server did not negotiate HTTP/3\n");
        return -1;
    }
    // QUIC 연결 위에 HTTP/3 연결 객체를 생성하고 임시 설정 객체를 해제한다.
    quiche_h3_config *h3_config = quiche_h3_config_new();
    if (!h3_config) return -1;
    c->h3 = quiche_h3_conn_new_with_transport(c->quic, h3_config);
    quiche_h3_config_free(h3_config);
    if (!c->h3) return -1;

    // 본문의 전체 길이를 십진수 문자열로 만들어 Content-Length에 넣는다.
    char length[32];
    uint64_t size = req->upload ? req->upload_size : req->body_len;
    snprintf(length, sizeof(length), "%" PRIu64, size);
    // HTTP/3 필수 의사 헤더와 일반 헤더를 배열로 구성한다. 각 항목은 이름/값의 포인터와 길이를 가진다.
    quiche_h3_header headers[] = {
        {(uint8_t *) ":method", 7, (uint8_t *) req->method, strlen(req->method)},
        {(uint8_t *) ":scheme", 7, (uint8_t *) "https", 5},
        {(uint8_t *) ":authority", 10, (uint8_t *) c->host, strlen(c->host)},
        {(uint8_t *) ":path", 5, (uint8_t *) req->path, strlen(req->path)},
        {(uint8_t *) "user-agent", 10, (uint8_t *) "h3-team-chat", 12},
        {(uint8_t *) "x-user", 6, (uint8_t *) req->user, strlen(req->user)},
        {(uint8_t *) "content-type", 12, (uint8_t *) req->type, strlen(req->type)},
        {(uint8_t *) "content-length", 14, (uint8_t *) length, strlen(length)},
        {(uint8_t *) "x-client-id", 11, NULL, 0},
        {(uint8_t *) "x-file-name", 11, NULL, 0},
    };
    // 대화형 세션에서 환경변수로 공유하는 클라이언트 식별자를 읽는다.
    const char *client_id = getenv("H3_CLIENT_ID");
    // 처음 여덟 헤더는 기본값이며, 나머지는 조건이 충족될 때만 전송한다.
    size_t header_count = 8;
    if (client_id && *client_id) {
        headers[8].value = (uint8_t *) client_id;
        headers[8].value_len = strlen(client_id);
        header_count++;
    }
    // 파일 업로드에 파일 이름 정보가 있으면 현재 헤더 배열의 다음 위치에 추가한다.
    if (req->upload && req->file_name_hex[0]) {
        headers[header_count] = (quiche_h3_header) {
            (uint8_t *) "x-file-name", 11,
            (uint8_t *) req->file_name_hex, strlen(req->file_name_hex)
        };
        header_count++;
    }
    // 본문이 없는 요청은 헤더 전송과 함께 송신 방향을 종료한다.
    bool body = req->upload != NULL || req->body_len != 0;
    // HTTP/3 요청을 열고 반환된 스트림 ID를 이후 본문 송신 및 응답 처리에 사용한다.
    req->stream = quiche_h3_send_request(c->h3, c->quic, headers,
                                          header_count, !body);
    if (req->stream < 0) {
        fprintf(stderr, "could not send HTTP/3 request: %" PRId64 "\n", req->stream);
        return -1;
    }
    req->fin_sent = !body;
    return 0;
}

static int send_body(struct connection *c, struct request *req) {
    // 일반 파일은 16KiB씩 읽고, quiche가 일부만 받으면 chunk_sent부터 다시 보낸다.
    // QUIC 흐름 제어로 지금 보낼 수 없으면 다음 이벤트 루프에서 재시도한다.
    // HTTP/3 연결이 아직 없거나 FIN을 이미 보냈다면 현재 호출에서는 아무것도 하지 않는다.
    if (!c->h3 || req->fin_sent) return 0;
    for (;;) {
        const uint8_t *data;
        size_t available;
        // 일반 파일은 스트리밍 방식, 메시지 및 작은 미디어는 메모리 방식으로 처리한다.
        if (req->upload) {
            // 현재 청크가 모두 처리되고 파일에 남은 데이터가 있는 경우에만 다음 청크를 읽는다.
            if (req->chunk_sent == req->chunk_len && req->upload_sent < req->upload_size) {
                // 남은 파일 크기와 FILE_CHUNK 중 작은 값을 선택해 마지막 청크도 정확히 읽는다.
                size_t amount = req->upload_size - req->upload_sent > FILE_CHUNK ?
                                FILE_CHUNK : (size_t) (req->upload_size - req->upload_sent);
                req->chunk_len = fread(req->chunk, 1, amount, req->upload);
                req->chunk_sent = 0;
                // 초기에 확인한 파일 크기만큼 읽을 수 없다면 전송을 실패로 처리한다.
                if (req->chunk_len != amount) {
                    fprintf(stderr, "input file changed or could not be read\n");
                    return -1;
                }
            }
            // 이미 받아들여진 청크 앞부분을 건너뛰고 남은 부분만 quiche에 넘긴다.
            data = req->chunk + req->chunk_sent;
            available = req->chunk_len - req->chunk_sent;
        } else {
            // 메모리 본문 역시 누적 전송 위치부터 남은 바이트를 지정한다.
            data = req->body + req->body_sent;
            available = req->body_len - req->body_sent;
        }
        if (available == 0) {
            // 마지막 바이트를 보낸 뒤 FIN을 보내 이 요청 본문의 끝을 알린다.
            // 빈 본문과 fin=true를 사용해 스트림 송신 방향의 종료를 요청한다. 연결 전체를 종료하는 것은 아니다.
            ssize_t n = quiche_h3_send_body(c->h3, c->quic, req->stream, NULL, 0, true);
            if (n == 0) { req->fin_sent = true; return 0; }
            // 지금 FIN을 처리할 수 없다면 오류로 종료하지 않고 다음 이벤트 루프에서 다시 시도한다.
            if (n == QUICHE_H3_ERR_DONE) return 0;
            fprintf(stderr, "HTTP/3 FIN error: %zd\n", n);
            return -1;
        }
        // quiche가 이번에 받아들일 수 있는 만큼 본문을 전달한다. 반환값은 실제 수락량이다.
        ssize_t n = quiche_h3_send_body(c->h3, c->quic, req->stream, data, available, false);
        if (n > 0) {
            // 실제로 수락된 양만큼 현재 청크 위치 및 누적 파일 전송량을 갱신한다.
            if (req->upload) {
                req->chunk_sent += (size_t) n;
                req->upload_sent += (size_t) n;
                show_progress(req, true, false);
            } else req->body_sent += (size_t) n;
            continue;
        }
        // 흐름 제어 또는 송신 용량 등으로 즉시 진행할 수 없으면 이벤트 루프로 돌아간다.
        if (n == QUICHE_H3_ERR_DONE) return 0;
        fprintf(stderr, "HTTP/3 body error: %zd\n", n);
        return -1;
    }
}

static int process_events(struct connection *c, struct request *req) {
    // HEADERS에서 저장 경로를 확정하고 DATA를 파일 또는 화면에 쓴다.
    // FINISHED에서는 수신 바이트 수와 Content-Length가 같은지 확인한다.
    quiche_h3_event *event;
    int64_t stream;
    // HTTP/3에서 처리할 이벤트가 있는 동안 스트림 ID와 이벤트 객체를 읽는다.
    while ((stream = quiche_h3_conn_poll(c->h3, c->quic, &event)) >= 0) {
        // 이 요청에 해당하지 않는 이벤트는 해제하고 건너뛴다.
        if (stream != req->stream) { quiche_h3_event_free(event); continue; }
        int type = quiche_h3_event_type(event);
        // 응답 HEADERS 이벤트: 상태 코드, 길이 및 선택적인 파일명 정보가 들어 있다.
        if (type == QUICHE_H3_EVENT_HEADERS) {
            // 헤더 파싱 실패, 상태 코드 누락, Content-Length 누락을 이 앱의 실패 조건으로 처리한다.
            if (quiche_h3_event_for_each_header(event, response_header, req) != 0 ||
                req->status == 0 || !req->have_length) req->failed = true;
            // 자동 파일명 모드이며 유효한 이름이 있으면 기본 저장 경로를 대체한다.
            if (req->auto_name && req->suggested_name[0])
                req->output_path = req->suggested_name;
            // 다운로드는 정상 200 응답인 경우에만 저장 파일을 생성한다.
            if (!req->failed && req->output_path && req->status == 200) {
                // O_EXCL로 기존 파일을 덮어쓰지 않는다. 서버가 보낸 이름도 검증을 통과해야 한다.
                // O_CREAT|O_EXCL은 파일이 이미 있으면 실패하도록 한다. 0600은 생성 파일의 소유자 읽기/쓰기 권한이다.
                int fd = open(req->output_path, O_CREAT | O_EXCL | O_WRONLY, 0600);
                if (fd < 0) { perror("open output"); req->failed = true; }
                else {
                    // 파일 디스크립터를 stdio 스트림으로 변환한다. 실패하면 새로 생성한 파일을 제거한다.
                    req->output = fdopen(fd, "wb");
                    if (!req->output) { close(fd); unlink(req->output_path); req->failed = true; }
                    else req->output_created = true;
                }
                // 다운로드 속도 측정을 파일 생성 시점부터 다시 시작한다.
                if (!req->failed) req->started = now_seconds();
            }
        // DATA 이벤트: 서버에서 받은 HTTP/3 본문을 읽는다.
        } else if (type == QUICHE_H3_EVENT_DATA) {
            uint8_t buf[65535];
            ssize_t n;
            // 한 번의 이벤트에서 현재 읽을 수 있는 본문 데이터를 반복해서 가져온다.
            while ((n = quiche_h3_recv_body(c->h3, c->quic, stream, buf, sizeof(buf))) > 0) {
                // 다운로드라면 파일로, 그 외 응답이라면 지정된 출력 스트림으로 기록한다.
                FILE *dest = req->output ? req->output : req->display;
                if (!dest || fwrite(buf, 1, (size_t) n, dest) != (size_t) n) {
                    perror("write response"); req->failed = true; break;
                }
                // 성공적으로 기록한 바이트 수를 누적한다.
                req->received += (size_t) n;
                if (req->output) show_progress(req, false, false);
            }
            // 더 읽을 데이터가 없다는 DONE 외의 음수는 실패로 처리한다.
            if (n < 0 && n != QUICHE_H3_ERR_DONE) req->failed = true;
        // FINISHED 이벤트: 응답 스트림이 종료됐음을 나타낸다.
        } else if (type == QUICHE_H3_EVENT_FINISHED) {
            req->finished = true;
            // 수신 바이트 수와 서버가 명시한 본문 크기가 다르면 불완전한 응답으로 처리한다.
            if (!req->have_length || req->received != req->expected) {
                fprintf(stderr, "incomplete response: expected %" PRIu64 ", got %" PRIu64 " bytes\n",
                        req->expected, req->received);
                req->failed = true;
            }
        // 스트림 RESET이나 연결 GOAWAY를 이 요청의 실패로 처리한다.
        } else if (type == QUICHE_H3_EVENT_RESET || type == QUICHE_H3_EVENT_GOAWAY) {
            fprintf(stderr, "HTTP/3 request reset or connection draining\n");
            req->failed = true;
        }
        // 이벤트 객체는 매번 해제한다. 완료 또는 실패 시 이벤트 순회를 중단한다.
        quiche_h3_event_free(event);
        if (req->failed || req->finished) break;
    }
    return req->failed ? -1 : 0;
}

static void print_stats(struct connection *c, struct request *req) {
    // 전송 완료 시 QUIC 손실·RTT·혼잡 윈도우를 보여 네트워크 상태를 설명할 수 있게 한다.
    // QUIC 객체가 존재하고 진행률 또는 H3_STATS 옵션이 활성화된 경우에만 통계를 출력한다.
    if (!c->quic || (!req->progress && !getenv("H3_STATS"))) return;
    quiche_stats stats;
    quiche_path_stats path;
    // 연결 전체 통계와 첫 번째 네트워크 경로의 통계를 가져온다.
    quiche_conn_stats(c->quic, &stats);
    if (quiche_conn_path_stats(c->quic, 0, &path) != 0) return;
    // 패킷 수, RTT(나노초를 밀리초로 변환), 혼잡 윈도우, 송수신 바이트 및 재전송 스트림 바이트를 출력한다.
    fprintf(stderr, "QUIC: sent=%zu recv=%zu lost=%zu packets; RTT=%.1f ms; cwnd=%zu bytes; wire=%" PRIu64 "/%" PRIu64 " bytes; retransmitted=%" PRIu64 " bytes\n",
            stats.sent, stats.recv, stats.lost, path.rtt / 1e6, path.cwnd,
            path.sent_bytes, path.recv_bytes, path.stream_retrans_bytes);
}

static int perform(const char *host, const char *port, struct request *req) {
    // 하나의 요청을 끝낼 때까지 QUIC 타이머, UDP 수신, HTTP/3 이벤트를 순서대로 처리한다.
    // poll()의 대기 시간은 quiche 타임아웃에 맞춰 재전송 기회를 놓치지 않게 한다.
    // 연결 구조체를 초기화한다. 지정하지 않은 필드는 0/NULL로 초기화된다.
    struct connection c = {.fd = -1, .host = host};
    req->stream = -1;
    req->started = now_seconds();
    // 기본 반환값을 실패(1)로 설정해 중간 오류에도 공통 정리 경로를 사용한다.
    int result = 1;
    if (make_connection(&c, port) != 0) goto done;
    for (;;) {
        // 응답이 완료되기 전 연결이 닫히면 현재 요청을 중단한다.
        if (quiche_conn_is_closed(c.quic)) {
            fprintf(stderr, "QUIC connection closed before response completed\n");
            break;
        }
        // QUIC 핸드셰이크가 끝난 후 한 번만 HTTP/3 연결 및 요청을 시작한다.
        if (quiche_conn_is_established(c.quic) && !c.h3 && start_request(&c, req) != 0) break;
        // 보낼 본문을 quiche에 공급하고, 받은 HTTP/3 이벤트를 처리한 뒤 송신 패킷을 UDP로 내보낸다.
        if (send_body(&c, req) != 0) break;
        if (c.h3 && process_events(&c, req) != 0) break;
        if (flush_packets(&c) != 0) break;
        // 응답 처리 완료 후 HTTP 상태 코드가 2xx 범위인지 확인해 성공 여부를 결정한다.
        if (req->finished) {
            result = req->status >= 200 && req->status < 300 ? 0 : 1;
            break;
        }
        // QUIC이 다음 타이머 이벤트까지 요구하는 시간(나노초)을 얻는다.
        uint64_t nanos = quiche_conn_timeout_as_nanos(c.quic);
        // poll의 밀리초 단위로 올림 변환하고 최대 30초로 제한한다. UINT64_MAX도 30초로 대체한다.
        int timeout = nanos == UINT64_MAX ? 30000 :
                      nanos / 1000000 > 30000 ? 30000 : (int) ((nanos + 999999) / 1000000);
        // UDP 소켓을 POLLIN 대상으로 등록하여 수신 가능한 데이터가 생길 때까지 기다린다.
        struct pollfd pfd = {.fd = c.fd, .events = POLLIN};
        int ready = poll(&pfd, 1, timeout);
        // 시그널에 의해 대기가 중단되면 이벤트 루프를 재시도한다.
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { perror("poll UDP"); break; }
        // 대기 시간이 끝났으면 quiche 타이머 처리 함수를 호출한다. 손실 복구 등은 라이브러리가 담당한다.
        if (ready == 0) quiche_conn_on_timeout(c.quic);
        // UDP 수신 준비 이벤트이면 대기 중인 패킷을 읽는다.
        else if (pfd.revents & POLLIN) {
            if (receive_packets(&c) != 0) break;
        } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "UDP socket error\n"); break;
        }
    }
done:
    // 실패했을 때 부분 다운로드 파일만 지운다. 이미 있던 파일은 O_EXCL 덕분에 건드리지 않는다.
    // 출력 스트림을 닫으며 버퍼 기록 오류가 발견되면 요청 결과를 실패로 변경한다.
    if (req->output && fclose(req->output) != 0) result = 1;
    req->output = NULL;
    // 새로 만든 다운로드 파일만 실패 시 제거한다. 최종 진행률도 출력한다.
    if (req->output_created) {
        if (result != 0) unlink(req->output_path);
        show_progress(req, false, true);
    } else if (req->upload && req->progress) show_progress(req, true, true);
    // QUIC 객체를 해제하기 전에 통계를 읽는다.
    print_stats(&c, req);
    // 상위 HTTP/3 객체, 하위 QUIC 객체, 설정, UDP 소켓 순으로 자원을 정리한다.
    if (c.h3) quiche_h3_conn_free(c.h3);
    if (c.quic) quiche_conn_free(c.quic);
    if (c.config) quiche_config_free(c.config);
    if (c.fd >= 0) close(c.fd);
    return result;
}

// 사용자 이름은 1~20바이트이며 ASCII 영문자, 숫자, 밑줄만 허용한다.
static bool valid_user(const char *name) {
    size_t n = strlen(name);
    if (n < 1 || n > 20) return false;
    for (size_t i = 0; i < n; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') ||
              (name[i] >= 'A' && name[i] <= 'Z') ||
              (name[i] >= '0' && name[i] <= '9') || name[i] == '_')) return false;
    return true;
}

// 파일 ID의 형식을 검사한다. 32자리면 blob ID로 분류하고 그 외에는 숫자만 허용한다.
static bool valid_id(const char *id, bool *blob) {
    size_t n = strlen(id);
    *blob = n == 32;
    if (n == 0 || n > 32) return false;
    for (size_t i = 0; i < n; i++)
        if (!((id[i] >= '0' && id[i] <= '9') ||
              (*blob && id[i] >= 'a' && id[i] <= 'f'))) return false;
    return true;
}

static int refresh_chat(const char *host, const char *port, const char *user,
                        unsigned long *last_id, char *last_online, size_t online_cap) {
    // /events 전체를 받아 새 이벤트 ID와 바뀐 온라인 목록만 출력한다.
    // 서버는 최근 기록만 보관하므로 클라이언트가 중복 표시를 직접 막는다.
    // 응답을 화면으로 바로 출력하지 않고 메모리 스트림에 저장한 뒤 분석한다.
    char *events = NULL;
    size_t length = 0;
    FILE *capture = open_memstream(&events, &length);
    if (!capture) return -1;
    // GET /events 요청을 생성하여 현재 사용자에게 제공되는 이벤트 목록을 받는다.
    struct request req = {.method="GET", .path="/events", .type="text/plain",
                          .user=user, .display=capture};
    int result = perform(host, port, &req);
    // 메모리 스트림을 닫아 응답 문자열과 길이가 확정되도록 한다.
    if (fclose(capture) != 0) result = 1;
    int shown = 0;
    if (result == 0 && events) {
        unsigned long maximum = 0;
        // 첫 번째 순회에서는 각 줄 앞의 숫자와 구분자(" | ")를 검사해 최대 이벤트 ID를 구한다.
        for (char *line = events; *line;) {
            char *after;
            unsigned long id = strtoul(line, &after, 10);
            if (after != line && strncmp(after, " | ", 3) == 0 && id > maximum)
                maximum = id;
            line = strchr(line, '\n');
            if (!line) break;
            line++;
        }
        // 서버 재시작으로 이벤트 ID가 1부터 다시 시작하면 클라이언트 기준도 초기화한다.
        if (maximum < *last_id) *last_id = 0;
        // 두 번째 순회에서는 줄바꿈을 널 문자로 바꿔 개별 문자열로 처리한다.
        for (char *line = events; *line;) {
            char *end = strchr(line, '\n');
            if (end) *end = '\0';
            // 접속자 목록이 이전 목록과 다를 때에만 출력하고 이전 값을 갱신한다.
            if (strncmp(line, "online: ", 8) == 0 && strcmp(line, last_online) != 0) {
                printf("[%s]\n", line);
                snprintf(last_online, online_cap, "%s", line);
                shown++;
            }
            // 이벤트 ID가 마지막으로 처리한 ID보다 크면 새 메시지로 출력한다.
            char *after;
            unsigned long id = strtoul(line, &after, 10);
            if (after != line && strncmp(after, " | ", 3) == 0) {
                if (id > *last_id) { printf("%s\n", line); shown++; }
            }
            if (!end) break;
            line = end + 1;
        }
        // 최대 ID를 다음 조회의 중복 방지 기준으로 저장한다.
        *last_id = maximum;
        fflush(stdout);
    }
    // open_memstream이 할당한 응답 버퍼를 해제한다.
    free(events);
    return result == 0 ? shown : -1;
}

static int chat(const char *self, const char *host, const char *port, const char *user) {
    // 실행할 때마다 임시 ID를 생성해 닉네임과 함께 /join한다. ID는 인증 수단이 아니다.
    // /events 조회가 접속 유지 신호이므로 채팅 루프는 약 2초마다 계속 조회한다.
    // 16바이트의 임시 클라이언트 ID를 운영체제 난수로 생성한다.
    uint8_t random_id[16];
    int random_fd = open("/dev/urandom", O_RDONLY);
    if (random_fd < 0) return 1;
    size_t read_total = 0;
    // read는 짧게 반환할 수 있으므로 필요한 길이를 모두 읽을 때까지 반복한다.
    while (read_total < sizeof(random_id)) {
        ssize_t n = read(random_fd, random_id + read_total, sizeof(random_id) - read_total);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(random_fd); return 1; }
        read_total += (size_t) n;
    }
    close(random_fd);
    // 16바이트 난수를 32자리 16진수 문자열로 변환하고 널 종료 공간을 확보한다.
    char client_id[33] = {0};
    for (size_t i = 0; i < sizeof(random_id); i++)
        snprintf(client_id + i * 2, 3, "%02x", random_id[i]);
    // 환경변수로 저장하면 이후 요청 및 exec된 파일 전송 프로세스에도 같은 ID를 전달할 수 있다.
    if (setenv("H3_CLIENT_ID", client_id, 1) != 0) return 1;
    chat_session = true;
    // POST /join을 전송해 서버에 입장 상태를 등록한다.
    struct request entered = {.method="POST", .path="/join", .type="text/plain",
                              .user=user, .display=stdout};
    if (perform(host, port, &entered) != 0) return 1;

    // 마지막 이벤트 ID, 온라인 목록, 입력 버퍼, 자식 전송 상태를 초기화한다.
    unsigned long last_id = 0;
    char last_online[1024] = {0};
    char *line = NULL;
    size_t cap = 0;
    int result = 0;
    pid_t transfer_pid = 0;
    const char *transfer_action = NULL;
    // stdin 버퍼링을 비활성화하여 poll 기반 입력 확인과 stdio 입력을 함께 사용한다.
    setvbuf(stdin, NULL, _IONBF, 0);
    puts("Chat mode: type a message, /file <path>, /get <id> [output], /list, /help, or /quit. New events appear every 2 seconds.");
    // 입장 직후 이벤트 목록을 한 번 조회한다.
    if (refresh_chat(host, port, user, &last_id, last_online, sizeof(last_online)) < 0) {
        result = 1;
        goto done;
    }
    fputs("> ", stdout); fflush(stdout);
    for (;;) {
        // 파일 전송 자식 프로세스의 종료를 비차단으로 확인해 채팅 입력을 계속 받는다.
        if (transfer_pid > 0) {
            int status;
            // WNOHANG으로 자식이 아직 실행 중이어도 부모가 기다리지 않도록 한다.
            pid_t done = waitpid(transfer_pid, &status, WNOHANG);
            if (done > 0) {
                // 정상 종료했고 종료 코드가 0일 때만 파일 전송 성공으로 표시한다.
                printf("\n[file %s %s]\n", transfer_action,
                       WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "complete" : "failed");
                transfer_pid = 0;
                fputs("> ", stdout); fflush(stdout);
            } else if (done < 0 && errno != EINTR) {
                perror("waitpid");
                transfer_pid = 0;
            }
        }
        // 표준 입력의 읽기 준비 여부를 최대 2000ms 기다린다. 이 poll은 UDP 소켓용 poll과 별개다.
        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
        int n = poll(&pfd, 1, 2000);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { perror("poll input"); result = 1; break; }
        // 입력 대기가 만료되면 서버에 이벤트 목록을 요청하고 신규 메시지가 있을 때 프롬프트를 다시 출력한다.
        if (n == 0) {
            // 입력이 없어도 /events를 호출해야 서버의 15초 접속 만료를 피할 수 있다.
            int shown = refresh_chat(host, port, user, &last_id,
                                     last_online, sizeof(last_online));
            if (shown < 0) fprintf(stderr, "refresh failed\n");
            if (shown > 0) { fputs("> ", stdout); fflush(stdout); }
            continue;
        }
        // 읽기 가능 또는 입력 종료 상태를 확인한 후 getline으로 한 줄을 읽는다.
        if (!(pfd.revents & (POLLIN | POLLHUP))) continue;
        ssize_t count = getline(&line, &cap, stdin);
        if (count < 0) break;
        // LF 및 CR을 제거하여 명령과 메시지에 줄바꿈 문자가 포함되지 않도록 한다.
        if (count && line[count-1] == '\n') line[--count] = '\0';
        if (count && line[count-1] == '\r') line[--count] = '\0';
        if (!strcmp(line, "/quit")) break;
        if (!strcmp(line, "/help")) { puts("/file <path> uploads; /get <id> [output] downloads; /list refreshes; /quit exits; other text sends a message."); }
        else if (!strcmp(line, "/list")) {
            refresh_chat(host, port, user, &last_id, last_online, sizeof(last_online));
        }
        // 파일 전송 관련 채팅 명령을 구분한다. 업로드 경로는 전체 나머지 문자열을 사용한다.
        else if (strncmp(line, "/file ", 6) == 0 || strncmp(line, "/get ", 5) == 0) {
            // /get의 저장 이름은 생략할 수 있다. 생략하면 응답 헤더의 원래 이름을 쓴다.
            bool download = line[1] == 'g';
            char *id_or_path = line + (download ? 5 : 6);
            // 다운로드는 ID 뒤 공백에서 선택적 저장 이름을 분리한다.
            char *output = download ? strchr(id_or_path, ' ') : NULL;
            if (output) {
                *output++ = '\0';
                while (*output == ' ') output++;
            }
            // ID 형식 및 필수 인자를 검사하고 동시에 하나의 파일 전송만 허용한다.
            bool blob;
            if (!*id_or_path || (download && !valid_id(id_or_path, &blob)))
                fprintf(stderr, "usage: /%s %s\n", download ? "get" : "file",
                        download ? "<id> [output]" : "<path>");
            else if (transfer_pid > 0) fprintf(stderr, "file transfer already in progress\n");
            else {
                // 큰 파일 전송 중에도 부모 채팅 루프가 접속 상태를 갱신한다.
                // fork로 자식 프로세스를 생성한다. 부모에는 자식 PID, 자식에는 0이 반환된다.
                transfer_pid = fork();
                if (transfer_pid == 0) {
                    // 자식은 execl로 동일 프로그램을 get/file 모드로 실행한다. 성공 시 기존 자식 코드로 돌아오지 않는다.
                    if (download && output && *output)
                        execl(self, self, host, port, user, "get", id_or_path, output, (char *) NULL);
                    else if (download)
                        execl(self, self, host, port, user, "get", id_or_path, (char *) NULL);
                    else
                        execl(self, self, host, port, user, "file", id_or_path, (char *) NULL);
                    // execl 실패 시에만 오류를 출력하고 _exit(127)로 자식 프로세스를 종료한다.
                    perror("start file transfer");
                    _exit(127);
                }
                if (transfer_pid < 0) { perror("fork file transfer"); transfer_pid = 0; }
                // 부모는 전송 종류를 기록하고 입력 및 이벤트 조회 루프를 이어간다.
                else {
                    transfer_action = download ? "download" : "upload";
                    printf("[file %s started]\n", transfer_action);
                }
            }
        }
        else if (!strcmp(line, "/file") || !strcmp(line, "/get")) {
            fprintf(stderr, "usage: /file <path> or /get <id> [output]\n");
        }
        // 텍스트 메시지 크기는 최대 1024바이트다. 글자 수가 아니라 바이트 수 기준이다.
        else if (count > 1024) { fprintf(stderr, "message must be at most 1024 bytes\n"); }
        else if (count > 0) {
            // 일반 텍스트는 POST /message 본문으로 전달하고 성공하면 이벤트를 즉시 다시 조회한다.
            struct request req = {.method="POST", .path="/message", .type="text/plain",
                                  .user=user, .body=(uint8_t *) line, .body_len=(size_t) count,
                                  .display=stdout};
            if (perform(host, port, &req) == 0)
                refresh_chat(host, port, user, &last_id,
                             last_online, sizeof(last_online));
        }
        fputs("> ", stdout); fflush(stdout);
    }
done:
    // 채팅 종료 중 진행 중인 전송은 멈춘 뒤 /leave를 보내 즉시 퇴장 표시한다.
    // 종료할 때 전송 자식이 남아 있다면 SIGTERM을 전달한 뒤 waitpid로 회수한다.
    if (transfer_pid > 0) {
        kill(transfer_pid, SIGTERM);
        while (waitpid(transfer_pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    free(line);
    // POST /leave를 보내 서버에 퇴장을 알리고 채팅 모드를 해제한다.
    struct request left = {.method="POST", .path="/leave", .type="text/plain",
                           .user=user, .display=stdout};
    if (perform(host, port, &left) != 0) result = 1;
    chat_session = false;
    return result;
}

int main(int argc, char **argv) {
    // 셸 명령을 HTTP 메서드·경로·본문으로 변환하는 진입점이다.
    // chat만 계속 실행되고 나머지는 요청 한 번을 처리한 뒤 종료한다.
    // 실행 인자 수와 사용자 이름 형식부터 검사한다. 잘못된 사용은 종료 코드 2로 처리한다.
    if (argc < 5 || !valid_user(argc >= 4 ? argv[3] : "")) {
        fprintf(stderr, "usage: %s <host> <port> <user> list | send <text> | photo <jpg/png> | voice <ogg/wav> | file <path> | get <id> [output] | chat | enter | leave\n", argv[0]);
        return 2;
    }
    // 기본 요청은 GET /events이며 응답을 stdout에 기록한다.
    struct request req = {.method="GET", .path="/events", .type="text/plain",
                          .user=argv[3], .display=stdout};
    char path[64];
    char default_output[40];
    uint8_t *media = NULL;
    int code = 2;
    // chat 모드만 반복적인 입력 루프로 이동하고 다른 명령은 단일 요청으로 처리한다.
    if (!strcmp(argv[4], "chat") && argc == 5) return chat(argv[0], argv[1], argv[2], argv[3]);
    // list는 기본 GET /events를 그대로 사용한다. enter/leave는 POST 요청으로 변경한다.
    if (!strcmp(argv[4], "list") && argc == 5) {
    } else if ((!strcmp(argv[4], "enter") || !strcmp(argv[4], "leave")) && argc == 5) {
        req.method = "POST";
        req.path = !strcmp(argv[4], "enter") ? "/join" : "/leave";
    // send 명령은 입력 문자열을 메모리 본문으로 설정한다.
    } else if (!strcmp(argv[4], "send") && argc == 6) {
        req.method = "POST"; req.path = "/message";
        req.body = (uint8_t *) argv[5]; req.body_len = strlen(argv[5]);
        if (req.body_len < 1 || req.body_len > 1024) {
            fprintf(stderr, "message must be 1-1024 bytes\n"); return 2;
        }
    // 일반 파일 업로드는 POST /blob과 application/octet-stream을 사용한다.
    } else if (!strcmp(argv[4], "file") && argc == 6) {
        // basename만 서버에 보낸다. 로컬 전체 경로는 다른 사용자에게 노출하지 않는다.
        req.method = "POST"; req.path = "/blob"; req.type = "application/octet-stream";
        req.upload = fopen(argv[5], "rb");
        // fstat으로 열린 파일의 속성을 검사한다. 일반 파일이며 16GiB 이하인 경우만 허용한다.
        struct stat st;
        if (!req.upload || fstat(fileno(req.upload), &st) != 0 ||
            !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t) st.st_size > MAX_FILE_BYTES) {
            fprintf(stderr, "file must be regular and at most 16 GiB\n");
            if (req.upload) fclose(req.upload);
            return 2;
        }
        // 파일 크기를 기록하고 마지막 슬래시 뒤의 basename을 추출한다.
        req.upload_size = (uint64_t) st.st_size;
        const char *name = strrchr(argv[5], '/');
        name = name ? name + 1 : argv[5];
        // 공통 파일명 인코딩 함수로 헤더에 넣을 문자열을 생성한다.
        if (!h3_file_name_encode(name, req.file_name_hex)) {
            fprintf(stderr, "invalid file name\n");
            fclose(req.upload);
            return 2;
        }
        req.progress = true;
    // 사진과 음성은 일반 파일 업로드와 달리 작은 파일을 통째로 메모리에 읽는 경로다.
    } else if ((!strcmp(argv[4], "photo") || !strcmp(argv[4], "voice")) && argc == 6) {
        bool photo = !strcmp(argv[4], "photo");
        // 파일 이름의 확장자로 지원 형식을 검사한다. 실제 파일 내용의 형식 검증은 아니다.
        const char *dot = strrchr(argv[5], '.');
        if (!dot || (photo && strcmp(dot, ".jpg") && strcmp(dot, ".png")) ||
            (!photo && strcmp(dot, ".ogg") && strcmp(dot, ".wav"))) {
            fprintf(stderr, "supported formats: .jpg .png .ogg .wav\n"); return 2;
        }
        // 사진/음성에 해당하는 API 경로와 MIME 타입을 선택한다.
        req.method = "POST"; req.path = photo ? "/photo" : "/voice";
        req.type = photo ? (!strcmp(dot, ".png") ? "image/png" : "image/jpeg") :
                           (!strcmp(dot, ".ogg") ? "audio/ogg" : "audio/wav");
        FILE *input = fopen(argv[5], "rb");
        if (!input) { perror("open input"); return 1; }
        // 최대 허용 크기보다 1바이트 더 읽어 크기 초과 여부를 검출할 수 있게 한다.
        media = malloc(MAX_MEDIA + 1);
        if (!media) { fclose(input); return 1; }
        req.body_len = fread(media, 1, MAX_MEDIA + 1, input);
        fclose(input);
        // 빈 파일 및 최대 크기를 초과한 파일을 거부한다.
        if (!req.body_len || req.body_len > MAX_MEDIA) {
            fprintf(stderr, "file must be between 1 and %d bytes\n", MAX_MEDIA);
            free(media); return 2;
        }
        req.body = media;
    } else if (!strcmp(argv[4], "get") && (argc == 6 || argc == 7)) {
        // 저장 이름을 지정하지 않으면 우선 ID.bin으로 준비하고, 서버가 안전한 원래
        // 이름을 보내면 HEADERS 처리 시 그 이름으로 바꾼다.
        // 파일 ID 형식에 따라 일반 blob 다운로드 경로와 기존 미디어 파일 경로를 구분한다.
        bool blob;
        if (!valid_id(argv[5], &blob)) { fprintf(stderr, "invalid file ID\n"); return 2; }
        snprintf(path, sizeof(path), blob ? "/blob/%s" : "/file/%s", argv[5]);
        req.path = path; req.progress = true;
        // 명령에서 저장 경로를 지정하면 그대로 사용하고, 생략하면 자동 이름 모드를 활성화한다.
        if (argc == 7) req.output_path = argv[6];
        else {
            snprintf(default_output, sizeof(default_output), "%s.bin", argv[5]);
            req.output_path = default_output;
            req.auto_name = true;
        }
    } else {
        fprintf(stderr, "invalid command\n"); return 2;
    }
    // 준비한 요청을 실행한 뒤 입력 파일 및 동적 할당한 미디어 버퍼를 정리한다.
    code = perform(argv[1], argv[2], &req);
    if (req.upload) fclose(req.upload);
    free(media);
    return code;
}
