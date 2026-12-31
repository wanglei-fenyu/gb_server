.PHONY: build build-login build-mail build-chat build-robot run-login run-mail run-chat run-robot test test-nats vet tidy clean

SERVICES := login mail chat
# robot 是本地/CI 自测客户端，不部署，但与其他 cmd 一样纳入统一构建
TOOLS := robot relaytest relogintest
BIN_DIR := bin
ifeq ($(OS),Windows_NT)
EXT := .exe
else
EXT :=
endif
NATS_URL ?= nats://127.0.0.1:4222

build: $(addprefix build-,$(SERVICES)) $(addprefix build-,$(TOOLS))

build-robot:
	go build -trimpath -o $(BIN_DIR)/robot$(EXT) ./cmd/robot

# 网关原始字节中转/解码健壮性端到端验证工具（显式 -login/-nats 才连真实环境）
build-relaytest:
	go build -trimpath -o $(BIN_DIR)/relaytest$(EXT) ./cmd/relaytest

# 同账号重复登录（顶号）端到端验证工具
build-relogintest:
	go build -trimpath -o $(BIN_DIR)/relogintest$(EXT) ./cmd/relogintest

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

run-robot:
	go run ./cmd/robot -login http://127.0.0.1:18500 -n 3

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
