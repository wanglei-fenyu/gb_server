-- ============================================================================
-- tests/lua/lib/env.lua — Lua 集成测试公共配置与连接辅助
--
-- 默认连接参数由 resource/config/.env 提供（lua_runner.cpp 注入到 _gb_test_env），
-- 可用以下 GB_TEST_* 进程环境变量显式覆盖：
--   GB_TEST_REDIS_HOST / GB_TEST_REDIS_PORT / GB_TEST_REDIS_PASSWORD / GB_TEST_REDIS_DB
--   GB_TEST_PG_HOST / GB_TEST_PG_PORT / GB_TEST_PG_USER / GB_TEST_PG_PASSWORD / GB_TEST_PG_DATABASE
--   GB_TEST_NATS_URL
--   GB_TEST_ETCD_URL
--
-- 口令不写死在仓库里：优先读 .env 的 GB_REDIS_PASSWORD / GB_PG_PASSWORD，
-- 也可用 GB_TEST_REDIS_PASSWORD / GB_TEST_PG_PASSWORD 覆盖。
--
-- 注意：lib/ 不在 unit/ 与 integration/ 扫描目录下，不会被当成测试文件。
-- ============================================================================

local M = {}

local overrides = _gb_test_env or {}

local function pick(key, default)
    local v = overrides[key]
    if v == nil or v == "" then
        return default
    end
    return v
end

local function pick_num(key, default)
    return tonumber(pick(key, default))
end

M.redis = {
    host      = pick("redis_host", "127.0.0.1"),
    port      = pick_num("redis_port", 6379),
    password  = pick("redis_password", ""),
    db        = pick_num("redis_db", 0),
    pool_size = 2,
    timeout   = 5000,
}

M.pg = {
    host            = pick("pg_host", "127.0.0.1"),
    port            = pick_num("pg_port", 5432),
    user            = pick("pg_user", "fys"),
    password        = pick("pg_password", ""),
    database        = pick("pg_database", "mydb"),
    connect_timeout = 5,
}

M.mongo = {
    host        = pick("mongo_host", "127.0.0.1"),
    port        = pick_num("mongo_port", 27017),
    user        = pick("mongo_user", ""),
    password    = pick("mongo_password", ""),
    auth_source = pick("mongo_auth_source", ""),
    pool_size   = 2,
    op_threads  = 2,
}

M.nats_url = pick("nats_url", "nats://127.0.0.1:4222")
M.etcd_url = pick("etcd_url", "http://127.0.0.1:2379")
M.cluster  = pick("cluster", "test")

-- 本轮进程唯一后缀，避免与历史残留数据冲突
M.run_id = tostring(_gb_test_now_ms and _gb_test_now_ms() or 0)

--- 构造带测试前缀与运行后缀的唯一 key。
function M.key(name)
    return "gb_test:lua:" .. M.run_id .. ":" .. name
end

--- 构造 NTS/ETCD 等唯一 subject/prefix。
function M.unique(prefix)
    return prefix .. "." .. M.run_id
end

return M
