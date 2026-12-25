# syntax=docker/dockerfile:1

# 构建阶段：Go 1.26（nats.go v1.56 要求 go >= 1.26）
FROM golang:1.26-alpine AS build
WORKDIR /src

# 先拉依赖，利用 layer 缓存
COPY go.mod go.sum ./
RUN --mount=type=cache,target=/go/pkg/mod go mod download

COPY . .
RUN --mount=type=cache,target=/go/pkg/mod \
    --mount=type=cache,target=/root/.cache/go-build \
    CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o /out/server ./cmd/server

# 运行阶段：静态二进制 + 非 root 用户，无 shell
FROM gcr.io/distroless/static-debian12:nonroot
COPY --from=build /out/server /server
EXPOSE 18001
ENV GB_CONFIG_FILE=/app/res/config/config.yml
ENV GB_ENV_FILE=/app/res/config/.env
# 运行需挂载 res/config/（含 config.yml 与 .env）；端口来自 service_types[256].go_http + 实例号
USER nonroot:nonroot
ENTRYPOINT ["/server"]
