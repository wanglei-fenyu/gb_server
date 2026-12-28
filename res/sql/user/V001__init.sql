-- ============================================================================
-- user 库 / V001 — 账号与玩家基础数据
--
-- 本文件由 db_server 启动时按 schema_migrations 版本记录执行一次；
-- 后续改表结构请新增 V002__*.sql，不要直接改本文件。
-- 表名不写 schema 前缀：连接串带 options=-csearch_path=<GB_PG_SCHEMA>，
-- dev / test / prod 各自落到同名 schema。
-- ============================================================================

CREATE TABLE IF NOT EXISTS users (
    username   TEXT PRIMARY KEY,
    password   TEXT NOT NULL,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS players (
    player_id  BIGINT PRIMARY KEY,
    username   TEXT NOT NULL UNIQUE,
    level      INT NOT NULL DEFAULT 1,
    exp        BIGINT NOT NULL DEFAULT 0,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
