CC ?= cc
QUICHE_DIR ?= third_party/quiche
QUICHE_REV = 499e8a28828880b43b9c1b4d4a8f9a85c5a98e39
EV_ROOT ?= /usr
CERT_HOST ?= localhost
CFLAGS = -std=c11 -O2 -Wall -Wextra -fno-strict-aliasing -D_GNU_SOURCE -I$(QUICHE_DIR)/quiche/include -I$(EV_ROOT)/include
LDFLAGS = -lstdc++ -ldl -lpthread -lm
SERVER_LDFLAGS = -L$(EV_ROOT)/lib/x86_64-linux-gnu -Wl,-Bstatic -lev -Wl,-Bdynamic $(LDFLAGS)

.PHONY: all deps cert clean
all: bin/server bin/client

$(QUICHE_DIR)/Cargo.toml:
	git clone https://github.com/cloudflare/quiche.git $(QUICHE_DIR)
	cd $(QUICHE_DIR) && git checkout $(QUICHE_REV)
	cp quiche-Cargo.lock $(QUICHE_DIR)/Cargo.lock

$(QUICHE_DIR)/target/release/libquiche.a: $(QUICHE_DIR)/Cargo.toml
	cd $(QUICHE_DIR) && cargo build --locked --release --features ffi -p quiche

deps: $(QUICHE_DIR)/target/release/libquiche.a

bin/server: src/server.c src/file_name.h $(QUICHE_DIR)/target/release/libquiche.a
	mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $< $(QUICHE_DIR)/target/release/libquiche.a $(SERVER_LDFLAGS)

bin/client: src/client.c src/file_name.h $(QUICHE_DIR)/target/release/libquiche.a
	mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $< $(QUICHE_DIR)/target/release/libquiche.a $(LDFLAGS)

cert:
	openssl req -x509 -newkey rsa:2048 -nodes -keyout cert.key -out cert.crt -days 7 -subj '/CN=$(CERT_HOST)' -addext 'subjectAltName=DNS:$(CERT_HOST)'

clean:
	rm -f bin/server bin/client
