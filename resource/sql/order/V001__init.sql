-- ============================================================================
-- order 库 / V001 — 订单数据（示例业务表）
--
-- 目录名即 database 名；SQL 文件按 V<序号>__<描述>.sql 升序执行，
-- 已执行版本记在 <schema>.schema_migrations，不会重复跑。
-- ============================================================================

CREATE TABLE IF NOT EXISTS orders (
    order_id   BIGINT PRIMARY KEY,
    player_id  BIGINT NOT NULL,
    amount     BIGINT NOT NULL DEFAULT 0,
    status     TEXT NOT NULL DEFAULT 'pending',
    created_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
