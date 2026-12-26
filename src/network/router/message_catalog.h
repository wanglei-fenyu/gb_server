#pragma once
// ============================================================================
// src/network/router/message_catalog.h — 消息编号清单（唯一事实来源的 C++ 视图）
//
// 与 res/config/message_ids.yml、Go 侧 internal/common/msgids 语义一致：
//   type = segment * message_stride + index
// 职责单一：加载 + 校验 + 查询编号、段位、黑名单、protected；不碰网络、不碰业务。
// 段位是否已登记由调用方（读 config.yml 的 message_routes）通过 ValidateSegments
// 传入，本模块不依赖 ConfigLoader，便于独立单测。
// ============================================================================
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace gb::net
{

struct MessageEntry
{
    uint32_t    type{0};
    int         segment{0};
    int         index{0};
    std::string name;
    std::string proto;
    std::string transport; ///< internal / tcp / nats
    std::string app;       ///< 目标服务名（internal 时为空）
    std::string subject;   ///< NATS 订阅名（transport=nats 时有效）
    bool        group_scoped{false};
    bool        deprecated{false};
};

class MessageCatalog
{
public:
    /// 从 message_ids.yml 加载并做自校验（编号唯一、index < stride、protected 存在）。
    /// 失败返回 false，err 含具体条目名与原因。可重复调用（先 Clear）。
    bool Load(const std::string& path, std::string& err);
    void Clear();

    int  Stride() const { return stride_; }
    int  VirtualNodes() const { return virtual_nodes_; }

    const std::vector<MessageEntry>& Entries() const { return entries_; }
    const MessageEntry* Find(uint32_t type) const;
    const MessageEntry* FindByName(const std::string& name) const;

    /// type 所属段位；stride 未加载时返回 -1。
    int SegmentOf(uint32_t type) const;

    /// 校验所有 segment >= 4 的条目都已在 config.yml 的 message_routes 登记。
    /// internal_segment_max 为「进程内段位上界」（不含），默认 4（0..3）。
    bool ValidateSegments(const std::set<int>& registered_segments,
                          std::string& err, int internal_segment_max = 4) const;

    /// 应用黑名单（单编号 / 整段）。命中 protected 编号或其所在段直接失败。
    bool ApplyBlacklist(const std::set<uint32_t>& types,
                        const std::set<int>& segments, std::string& err);

    bool IsBlacklisted(uint32_t type) const;
    bool IsProtected(uint32_t type) const;
    const std::set<int>& BlacklistedSegments() const { return blacklist_segments_; }

private:
    int                    stride_{0};
    int                    virtual_nodes_{64};
    std::vector<MessageEntry> entries_;
    std::map<uint32_t, std::size_t> by_type_;
    std::map<std::string, std::size_t> by_name_;
    std::set<uint32_t>     protected_;
    std::set<uint32_t>     blacklist_types_;
    std::set<int>          blacklist_segments_;
};

} // namespace gb::net
