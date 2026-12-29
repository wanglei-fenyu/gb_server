// ============================================================================
// gb.base.misc — 基础工具聚合模块
//
// 实现按主题拆分为同目录模块分片（`export module gb.base.misc : <name>;`）：
//   atomic / singleton / time_util / strutil / md5 / env_file / res_path / snowflake
// 外部统一 `import gb.base.misc;`，由本主接口单元 re-export 全部分片；
// 分片之间的依赖用 `import :<name>;`（只有模块内部可见，不暴露给外部模块）。
// ============================================================================
export module gb.base.misc;

export import gb.base.define;

export import :atomic;
export import :singleton;
export import :time_util;
export import :strutil;
export import :md5;
export import :env_file;
export import :res_path;
export import :snowflake;
