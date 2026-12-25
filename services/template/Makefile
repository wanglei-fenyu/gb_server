.PHONY: build run test test-nats vet tidy docker deploy clean

BIN := bin/template-server
ifeq ($(OS),Windows_NT)
BIN := bin/template-server.exe
endif
NATS_URL ?= nats://127.0.0.1:4222

build:
	go build -trimpath -o $(BIN) ./cmd/server

run:
	go run ./cmd/server

test:
	go test ./...

# 需要可用的 NATS 服务；默认连本机，可覆盖：make test-nats NATS_URL=nats://host:4222
test-nats:
	SVC_TEST_NATS_URL=$(NATS_URL) go test ./internal/natsclient -run Integration -v

vet:
	go vet ./...

tidy:
	go mod tidy

docker:
	docker build -t gbserver/template .

# 生成单实例部署目录（含实例 .env、config.yml、启动脚本）；--out 相对项目根解析
DEPLOY_OUT ?= deploy/template
deploy: build
	python3 ../../tools/gen_deploy.py --template 1 --out $(DEPLOY_OUT) --go-bin-dir $(CURDIR)/bin --platform auto --force

clean:
	rm -rf bin
