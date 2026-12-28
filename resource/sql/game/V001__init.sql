-- ============================================================================
-- game 库 / V001 — 角色数据（示例业务表）
--
-- 新增细分业务表：在本目录加 V002__*.sql；
-- 新增业务库：在 resource/sql/ 下加一个同名目录并写 V001__init.sql。
-- ============================================================================

CREATE TABLE IF NOT EXISTS characters (
    character_id BIGINT PRIMARY KEY,
    player_id    BIGINT NOT NULL,
    name         TEXT NOT NULL,
    level        INT NOT NULL DEFAULT 1,
    created_at   TIMESTAMPTZ NOT NULL DEFAULT now()
);
