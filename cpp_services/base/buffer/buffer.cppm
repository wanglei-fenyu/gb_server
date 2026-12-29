// ============================================================================
// gb.base.buffer — 读写缓冲、缓冲区池、压缩流与 LZ4/Gzip 包装
// 分片：core（BufferHandle/TranBufPool/ReadBuffer/WriteBuffer）/ compression（压缩流接口与块压缩）/ lz4 / gzip
// ============================================================================
export module gb.base.buffer;
export import gb.base.define;
export import gb.base.misc;

export import :core;
export import :compression;
export import :lz4;
export import :gzip;
