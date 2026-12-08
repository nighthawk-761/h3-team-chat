# H3 Team Chat

Tailscale 네트워크에서 채팅, 사진·녹음 파일, 최대 16GiB의 일반 파일을 주고받는 HTTP/3 과제 프로젝트입니다. 서버와 클라이언트는 Linux/WSL에서 C와 quiche로 UDP 소켓을 직접 사용합니다.

## 바로 시작하기

**구성:** 서버와 모든 클라이언트를 WSL2 Ubuntu 22.04 또는 Linux에서 실행합니다. 두 PC 모두 같은 Tailscale tailnet에 로그인하세요. WSL을 쓰는 PC의 Tailscale은 Windows에만 설치합니다. 실시간 채팅은 하나의 공용 방이며 동시에 최대 32명이 참여할 수 있습니다. Windows 네이티브 채팅 클라이언트는 제공하지 않습니다.

**기존 버전에서 업데이트한다면:** 기존 서버와 채팅을 먼저 종료하고 Linux/WSL 배포 파일을 최신 Release로 교체하세요. 새 압축 파일을 기존 `h3chat-wsl` 폴더와 같은 위치에 풀면 `data/`의 저장 파일과 인증서가 유지됩니다. 새 폴더에 풀 경우에는 기존 `data/`와 `cert.crt`, `cert.key`, `invite.txt`를 함께 옮겨야 기존 파일 ID와 초대 파일을 계속 사용할 수 있습니다.

**1. 서버 PC의 WSL/Linux에서 다운로드하고 실행**

```sh
python3 -c 'import urllib.request; urllib.request.urlretrieve("https://github.com/nighthawk-761/h3-team-chat/releases/latest/download/h3chat-wsl-ubuntu22.04-x64.tar.gz", "h3chat-wsl.tar.gz")'
tar -xzf h3chat-wsl.tar.gz
cd h3chat-wsl
./h3chat.sh server
```

서버 터미널은 켜 두세요. 이 명령이 만든 `invite.txt`를 상대 PC에 전달합니다. **`cert.key`는 전달하지 마세요.**

**2. 다른 WSL/Linux PC에서 접속**

자기 PC에서 1번의 다운로드·압축 해제·`cd h3chat-wsl`까지만 실행하고, 서버에서 받은 `invite.txt`를 그 폴더에 넣은 다음:

```sh
./h3chat.sh chat invite.txt bob
```

`chat`은 접속 인원·닉네임과 새 메시지, 입장·퇴장을 약 2초마다 보여줍니다. 메시지를 입력하고 Enter를 누르면 전송됩니다. 채팅창에서 `/file /path/to/video.mp4`로 업로드하면 원래 파일 이름이 채팅 목록에 표시됩니다. 상대가 `/get 파일ID`를 입력하면 현재 폴더에 원래 이름으로 저장됩니다. 다른 이름으로 받으려면 `/get 파일ID 새이름.mp4`를 입력하세요. 경로에 공백이 있어도 따옴표 없이 입력합니다. 전송 중에도 채팅 상태가 갱신되며, `/quit`으로 나가면 진행 중인 전송이 취소됩니다.

```sh
./h3chat.sh join invite.txt bob send '안녕하세요'
./h3chat.sh join invite.txt bob list
./h3chat.sh join invite.txt bob photo picture.png
./h3chat.sh join invite.txt bob voice greeting.wav
./h3chat.sh join invite.txt bob file video.mp4
./h3chat.sh join invite.txt bob get 0123456789abcdef0123456789abcdef
```

`file`을 실행하면 32자리 ID가 출력됩니다. 상대는 `list`에서 같은 ID를 확인한 뒤 **예시의 `0123456789abcdef0123456789abcdef`를 실제 ID로 바꿔** `get`을 실행합니다. 이름을 생략하면 원래 이름으로 저장되며, 같은 이름의 파일이 이미 있으면 덮어쓰지 않고 실패합니다. **이전 버전에서 올린 파일에는 이름 기록이 없어** 이름을 생략하면 `파일ID.bin`으로 저장됩니다. 이미 올라간 파일의 원래 이름은 자동 복구할 수 없으므로 직접 저장 이름을 지정하거나 다시 업로드하세요. `photo`·`voice`는 최대 128KiB이므로 큰 사진·음성은 `file`로 보내세요. 일반 파일은 서버의 `data/`에 저장됩니다. 대용량 전송에는 속도 제한이 없으므로 PC·네트워크에 부하가 걸릴 수 있습니다. 처음에는 작은 파일로 연결을 확인하세요.

온라인 인원은 `chat`을 열어 둔 클라이언트만 셉니다. 같은 닉네임으로 두 명이 동시에 입장할 수 없습니다. 정상 종료는 즉시 퇴장으로 표시되고, 연결이 끊기면 약 15초 후 퇴장으로 표시됩니다. 닉네임은 영문·숫자·밑줄 1~20자이며 암호는 없습니다. 임시 클라이언트 ID는 실행할 때 자동 생성됩니다. **`invite.txt`는 서버 인증서를 확인하는 파일이지 입장권이나 사용자 인증 수단이 아닙니다.** 서버 접근 권한은 Tailscale tailnet/ACL로 관리하세요.

## 다운로드

[최신 Release](https://github.com/nighthawk-761/h3-team-chat/releases/latest)의 **Assets**에서 Linux/WSL 배포 파일을 받으세요. GitHub의 **Code → Download ZIP**은 실행 파일이 없는 소스 코드입니다.

| 파일 | 들어 있는 것 | 필요한 PC |
| --- | --- | --- |
| [h3chat-wsl-ubuntu22.04-x64.tar.gz](https://github.com/nighthawk-761/h3-team-chat/releases/latest/download/h3chat-wsl-ubuntu22.04-x64.tar.gz) | Linux 서버·클라이언트, 인증서 도구, WSL NAT용 UDP 중계 | Ubuntu 22.04 x86-64 또는 WSL2 Ubuntu 22.04 |

서버와 클라이언트는 모두 Linux/WSL에서 실행합니다. 한 파일을 받을 수 있는 사람 수에 별도 제한은 없지만, ID를 알고 서버에 접근할 수 있는 tailnet 사용자라면 누구나 받을 수 있습니다. WSL NAT 중계는 최대 32개의 동시 UDP 연결 매핑을 관리하며, 이는 채팅 사용자 수 제한과 다릅니다. 실제 동시 전송량은 PC·디스크·네트워크 성능에 따라 달라집니다.

## 준비

1. 모든 PC를 같은 [Tailscale tailnet](https://tailscale.com/kb/1017/install)에 연결합니다. Windows에서 WSL2를 쓸 때 Tailscale은 **Windows에만** 설치합니다.
2. 서버 PC의 Tailscale이 로그인되어 실행 중이어야 합니다. 실행 스크립트가 [MagicDNS](https://tailscale.com/kb/1081/magicdns) 이름과 Tailscale IP를 자동으로 읽습니다.
3. 서버의 UDP **4433** 포트로 클라이언트가 접근할 수 있어야 합니다. 포트 포워딩이나 Tailscale Funnel은 필요하지 않습니다.
4. 제공 배포 파일을 쓰면 Rust, quiche, OpenSSL CLI를 따로 설치할 필요가 없습니다. Ubuntu 22.04 기본 도구인 Python 3, `tar`, `ip`는 사용합니다.

### 서버가 WSL2인 경우

WSL 서버는 Windows Tailscale의 IPv4 주소를 자동으로 읽고, 배포 파일에 포함된 작은 UDP 중계 프로그램을 시작합니다. 중계 프로그램은 **Windows Tailscale IP의 UDP 4433에만** 바인딩하고 WSL 서버로 패킷을 전달합니다. 이 프로그램은 WSL NAT의 서버 접속 경로를 위한 것이며 Windows 채팅 클라이언트가 아닙니다. 따라서 WSL NAT에서도 `.wslconfig` 수정이나 `mirrored` 전환이 필요하지 않습니다. Windows와 WSL에 Tailscale을 중복 설치하지 마세요. 중계 프로그램이 Windows 방화벽에 차단되면 이 프로그램의 **Tailscale 피어 UDP 4433 수신만** 허용해야 합니다. 방화벽을 자동으로 변경하지는 않습니다.

이 개발 환경의 WSL NAT에서 WSL 클라이언트 연결과 파일 왕복을 확인했습니다. **다른 두 PC 간 Tailscale 연결은 아직 확인하지 못했습니다.**

## 서버 실행

WSL/Linux에서 다음 명령으로 배포 파일을 받고 실행합니다. 추가 패키지 설치는 필요하지 않습니다.

```sh
python3 -c 'import urllib.request; urllib.request.urlretrieve("https://github.com/nighthawk-761/h3-team-chat/releases/latest/download/h3chat-wsl-ubuntu22.04-x64.tar.gz", "h3chat-wsl.tar.gz")'
tar -xzf h3chat-wsl.tar.gz
cd h3chat-wsl
./h3chat.sh server
```

명령이 Tailscale 이름과 IP를 자동으로 확인하고 `cert.crt`, `cert.key`, `invite.txt`를 생성합니다. WSL에서는 Windows UDP 중계도 함께 시작합니다. 서버 터미널은 켜 둡니다. 직접 주소를 지정하는 `./h3chat.sh server <MagicDNS-이름> <바인딩-주소>`도 로컬 테스트용으로 남아 있습니다.

**`invite.txt`만** 신뢰할 수 있는 방법으로 팀원에게 전달하세요. WSL에서 Windows 탐색기로 복사하려면 `explorer.exe .`를 실행할 수 있습니다. 다른 PC에는 사설 파일 전송 등 신뢰할 수 있는 경로를 사용하세요. `cert.key`는 서버 밖으로 보내거나 GitHub에 올리면 안 됩니다. 인증서 유효 기간은 7일입니다. 만료되면 서버를 중지하고 새 폴더에 배포 파일을 다시 풀어 서버 명령을 실행한 뒤, 새 `invite.txt`를 팀원에게 전달하세요.

## WSL/Linux 클라이언트

WSL용 `tar.gz`를 풀고 서버의 `invite.txt`를 `h3chat-wsl` 폴더에 넣습니다.

```sh
cd h3chat-wsl
./h3chat.sh join invite.txt alice send '안녕하세요'
./h3chat.sh join invite.txt bob list
./h3chat.sh join invite.txt alice photo picture.png
./h3chat.sh join invite.txt bob voice greeting.wav
./h3chat.sh join invite.txt alice file large-video.mp4
./h3chat.sh join invite.txt bob get 0123456789abcdef0123456789abcdef
./h3chat.sh join invite.txt bob get 0123456789abcdef0123456789abcdef received-video.mp4
./h3chat.sh join invite.txt alice get 2 downloaded.png
./h3chat.sh join invite.txt alice chat
```

사용자 이름은 영문·숫자·밑줄 1~20자입니다. 텍스트는 최대 1KiB, JPG/PNG 사진과 OGG/WAV 녹음 파일은 최대 128KiB입니다. 큰 사진·음성도 일반 파일처럼 `file`로 보낼 수 있습니다. 일반 파일은 **최대 16GiB**이며 업로드와 다운로드 중 전체 파일을 메모리에 올리지 않습니다. `get`은 기존 파일을 덮어쓰지 않고, 전송이 실패하면 불완전한 다운로드 파일을 삭제합니다. 음성은 녹음 파일 전송이며 실시간 통화는 아닙니다.

`chat`은 입력한 한 줄을 메시지로 보내고, 2초마다 서버의 `/events`를 다시 읽어 새 항목을 출력합니다. `/file <path>`는 파일을 업로드하고 `/get <id> [output]`은 현재 폴더에 다운로드합니다. 저장 이름을 생략하면 업로드 당시 이름을 사용하며, 이름이 기록되지 않은 파일은 `ID.bin`으로 저장합니다. 동시에 한 파일만 전송합니다. `/list`는 즉시 새로 고침, `/help`는 명령 안내, `/quit`는 종료입니다. 각 새로 고침은 새 QUIC 연결을 사용하며 서버의 최근 100개 기록만 볼 수 있습니다. `file`과 `get`은 표준 오류에 진행률·평균 MiB/s·QUIC 패킷 수·손실·RTT·혼잡 윈도우·재전송 바이트를 표시합니다. 다른 명령의 QUIC 통계도 `H3_STATS=1 ./bin/client localhost 4433 alice list`처럼 켤 수 있습니다.

일반 파일은 서버 배포 폴더의 `data/`에 저장됩니다. 서버와 수신 PC에 파일 크기만큼 디스크 여유 공간이 필요합니다. 서버를 다시 시작해도 `data/`의 파일은 남고 ID로 받을 수 있지만, 최근 100개 항목의 메모리 기록은 사라지므로 ID를 별도로 보관하세요. 파일은 자동 삭제되지 않습니다. 이어받기 기능은 없어 전송이 끊기면 다시 시작해야 합니다. 서버 저장 공간은 운영자가 관리해야 합니다.

## 연결 문제 확인

| 증상 | 확인할 것 |
| --- | --- |
| `tailscale ping` 실패 | 두 PC의 Tailscale 로그인, 같은 tailnet, MagicDNS 이름 |
| Ping은 성공하지만 연결 실패 | 서버 실행 여부와 WSL NAT인 경우 Windows Tailscale UDP 4433 중계·방화벽 설정. Ping 성공만으로 앱 포트가 열린 것은 아닙니다. |
| `Server certificate differs from invite` | 서버에서 새 `invite.txt`를 다시 받아 이전 파일을 교체 |
| Linux 실행 파일이 실행되지 않음 | 제공 바이너리는 Ubuntu 22.04 x86-64 기준입니다. 다른 배포판에서는 아래 소스 빌드를 사용하세요. |

Tailscale 없이 WSL/Linux 한 PC에서 기능을 확인하려면 두 터미널을 열어 첫 터미널에서 `./h3chat.sh server localhost localhost`, 둘째 터미널에서 `./h3chat.sh join invite.txt alice send hello`를 실행하세요. 실제 WSL NAT 경로를 확인할 때는 인자 없는 `./h3chat.sh server`로 UDP 중계를 함께 시작하세요.

## 소스 빌드와 과제 제출

소스는 이 저장소의 **Code → Download ZIP** 또는 `git clone`으로 받습니다. Linux/WSL 빌드에는 C 컴파일러, `make`, Git, Rust/Cargo 1.88+, CMake, OpenSSL, `libev-dev`, `uthash-dev`, `pkg-config`, libclang이 필요합니다. Ubuntu 22.04의 `apt` Rust는 이 버전보다 낮으므로 [공식 rustup](https://rust-lang.org/install)으로 설치하세요. 이미 Rust 1.88+가 설치되어 있다면 rustup 설치 명령은 생략합니다. 첫 `make`는 고정된 quiche 버전과 Rust 의존성을 내려받아 빌드합니다.

```sh
git clone https://github.com/nighthawk-761/h3-team-chat.git
cd h3-team-chat
sudo apt update
sudo apt install build-essential git cmake openssl libev-dev uthash-dev pkg-config libclang-dev curl
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
. "$HOME/.cargo/env"
rustc --version
make
```

`make clean`은 `bin/server`와 `bin/client`만 지웁니다. 다시 빌드할 때는 `make`를 실행하세요. `bin/h3chat-relay-win.exe`는 별도 WSL NAT 중계 파일이므로 Linux `make`로 생성되지 않습니다. 일반 실행에는 이미 빌드된 Release 배포 파일을 쓰면 `make`가 필요하지 않습니다.

서버는 `./h3chat.sh server`(Tailscale 자동 설정) 또는 로컬 시험용 `./h3chat.sh server localhost localhost`로 시작합니다. 다른 터미널에서 서버가 만든 `invite.txt`로 `./h3chat.sh chat invite.txt alice`를 실행합니다. `h3chat.sh server`는 인증서를 자동 생성합니다. `make cert`는 직접 `bin/server`로 localhost 테스트를 할 때만 사용하세요. 생성된 localhost 인증서가 있으면 같은 폴더에서 Tailscale 서버를 자동 실행할 때 호스트 이름이 맞지 않습니다.

로컬 자동 테스트는 별도 소스 폴더에서 `make cert`, `./tests/smoke.sh`, `./tests/launcher-smoke.sh` 순서로 실행할 수 있습니다.

소스에서 WSL NAT 서버를 실행하려면 Windows Tailscale용 UDP 중계 파일도 필요합니다. `make`를 마친 소스 폴더에서 배포 파일의 중계 프로그램만 복사한 뒤 서버를 시작하세요.

```sh
cd ~/h3-team-chat
relay_dir=$(mktemp -d)
curl -fL 'https://github.com/nighthawk-761/h3-team-chat/releases/latest/download/h3chat-wsl-ubuntu22.04-x64.tar.gz' -o "$relay_dir/bundle.tar.gz"
tar -xzf "$relay_dir/bundle.tar.gz" -C "$relay_dir" h3chat-wsl/bin/h3chat-relay-win.exe
install -m 755 "$relay_dir/h3chat-wsl/bin/h3chat-relay-win.exe" bin/
./h3chat.sh server
```

서버 터미널을 켜 두고 생성된 `invite.txt`를 클라이언트에게 전달하세요. 중계 프로그램 자체를 소스에서 다시 빌드하려면 Visual Studio 2022 **Developer Command Prompt**에서 `build-wsl-relay.cmd`를 실행하고 결과 `bin\h3chat-relay-win.exe`를 WSL 프로젝트의 `bin/`에 복사합니다. Linux C 서버는 libev와 quiche, Linux 클라이언트는 `poll()`·UDP 소켓·quiche를 사용합니다.

### Linux 클라이언트 구현

`src/client.c`의 `open_udp()`는 서버 주소를 해석하고 UDP 소켓을 연결해 로컬 주소를 얻습니다. `make_connection()`은 초대 파일 인증서를 신뢰 기준으로 QUIC/TLS를 설정합니다. `flush_packets()`와 `receive_packets()`는 quiche 패킷을 UDP로 주고받고, `perform()`은 QUIC 타이머·핸드셰이크·HTTP/3 이벤트를 진행합니다. `send_body()`는 파일을 16KiB 단위로 읽으며 흐름 제어 때문에 남은 청크를 기억합니다. `process_events()`는 HTTP/3 응답과 `Content-Length`를 확인하고, 다운로드는 새 파일로만 저장하며 실패 시 삭제합니다. `chat()`은 `/join`·`/events`·`/message`·`/leave`를 사용해 접속 상태와 대화를 처리합니다.

과제 제출은 소스 코드, Makefile, README를 담은 ZIP으로 하세요. 팀원 이름·학번·담당 업무는 아래 표와 소스 파일 상단 주석에 기재했습니다. 컴파일된 바이너리, `cert.key`, `invite.txt`는 소스 제출물에 포함하지 마세요.

| 이름 | 학번 | 실제 담당 작업 |
| --- | --- | --- |
| 김원준 | 22011679 | `server.c` 소켓 프로그래밍 |
| 김성주 | 22011743 | `client.c` 소켓 프로그래밍 |

## 프로토콜과 범위

[HTTP/3 RFC 9114](https://www.rfc-editor.org/rfc/rfc9114.html)와 [QUIC RFC 9000](https://www.rfc-editor.org/rfc/rfc9000.html)을 사용합니다.

| 요청 | 기능 |
| --- | --- |
| `POST /message` | 텍스트 전송 (`x-user` 헤더) |
| `POST /photo` | JPEG/PNG 전송 |
| `POST /voice` | OGG/WAV 전송 |
| `POST /blob` | 일반 파일 스트리밍 업로드, 최대 16GiB. Linux 클라이언트는 `x-file-name`에 파일 이름의 16진수 인코딩을 전송 |
| `POST /join`, `POST /leave` | 임시 클라이언트 ID로 입장·퇴장 |
| `GET /events` | 온라인 인원·닉네임과 메시지·파일·입퇴장 목록 |
| `GET /file/<id>` | 원본 파일 다운로드 |
| `GET /blob/<32자리-ID>` | 일반 파일 스트리밍 다운로드. 이름이 저장된 경우 `x-file-name` 응답 헤더 포함 |

이전 Linux 클라이언트에서 로컬 **2GiB+1바이트 파일의 업로드·다운로드와 원본 비교**를 확인했습니다. 현재 클라이언트의 자동 테스트에서는 채팅·사진·음성·1MiB 일반 파일 왕복, 한글·공백이 있는 `.mp4` 이름과 확장자 없는 `hi` 이름 보존, 서버 재시작 후 원래 이름으로 다운로드, 기존 파일의 `ID.bin` 대체 이름, 닉네임 중복 거부와 입장·퇴장·시간 초과를 확인했습니다. 로컬 WSL 클라이언트 두 명의 대화형 채팅도 작은 메시지로 확인했습니다. 실제 다른 두 PC 사이의 Tailscale 경로, 32명 동시 채팅과 현재 Linux 클라이언트의 2GiB 초과 전송은 확인하지 못했습니다.

이 코드는 **사설 tailnet의 수업 시연용**입니다. 닉네임과 임시 ID는 인증 수단이 아니어서 다른 tailnet 사용자가 닉네임을 사칭할 수 있습니다. quiche 예제에서 가져온 stateless retry 토큰도 예측 가능합니다. 공개 인터넷에 서버를 노출하지 마세요. C 네트워크 코드는 [Cloudflare quiche 예제](https://github.com/cloudflare/quiche/tree/499e8a28828880b43b9c1b4d4a8f9a85c5a98e39/quiche/examples)를 참고했으며 원본 라이선스 고지가 소스에 남아 있습니다.
