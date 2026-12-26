.PHONY: build build-login build-mail build-chat run-login run-mail run-chat test test-nats vet tidy clean

SERVICES := login mail chat
BIN_DIR := bin
ifeq ($(OS),Windows_NT)
EXT := .exe
else
EXT :=
endif
NATS_URL ?= nats://127.0.0.1:4222

build: $(addprefix build-,$(SERVICES))

build-login:
	go build -trimpath -o $(BIN_DIR)/login-server$(EXT) ./cmd/login

build-mail:
	go build -trimpath -o $(BIN_DIR)/mail-server$(EXT) ./cmd/mail

build-chat:
	go build -trimpath -o $(BIN_DIR)/chat-server$(EXT) ./cmd/chat

run-login:
	go run ./cmd/login -t 5 -i 1

run-mail:
	go run ./cmd/mail -t 6 -i 1

run-chat:
	go run ./cmd/chat -t 7 -i 1

test:
	go test ./...

# 需要可用的 NATS 服务；默认连本机，可覆盖：make test-nats NATS_URL=nats://host:4222
test-nats:
	SVC_TEST_NATS_URL=$(NATS_URL) go test ./internal/common/natsclient -run Integration -v

vet:
	go vet ./...

tidy:
	go mod tidy

clean:
	rm -rf $(BIN_DIR)
