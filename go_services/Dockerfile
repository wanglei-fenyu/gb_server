# syntax=docker/dockerfile:1

# 构建阶段：Go 1.26（nats.go v1.56 要求 go >= 1.26）
# 通过 --build-arg SERVICE=login|mail|chat 选择业务模块
ARG SERVICE=login
FROM golang:1.26-alpine AS build
ARG SERVICE=login
WORKDIR /src

# 先拉依赖，利用 layer 缓存
COPY go.mod go.sum ./
RUN --mount=type=cache,target=/go/pkg/mod go mod download

COPY . .
RUN --mount=type=cache,target=/go/pkg/mod \
    --mount=type=cache,target=/root/.cache/go-build \
    CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o /out/server ./cmd/${SERVICE}

# 运行阶段：静态二进制 + 非 root 用户，无 shell
FROM gcr.io/distroless/static-debian12:nonroot
COPY --from=build /out/server /server
# Go 服务端口按 app_type 分块：login=18500 / mail=18600 / chat=18700
EXPOSE 18500 18600 18700
ENV GB_CONFIG_FILE=/app/resource/config/config.yml
ENV GB_ENV_FILE=/app/resource/config/.env
# 运行需挂载 resource/config/（含 config.yml 与 .env）；启动参数与 C++ 一致：
#   -t 5 -i 1 -e /app/resource/config/.env -r /app/resource   (login, 18500)
#   -t 6 -i 1 -e /app/resource/config/.env -r /app/resource   (mail, 18600)
#   -t 7 -i 1 -e /app/resource/config/.env -r /app/resource   (chat, 18700)
USER nonroot:nonroot
ENTRYPOINT ["/server"]
