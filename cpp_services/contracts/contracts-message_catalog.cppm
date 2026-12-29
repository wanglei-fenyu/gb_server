// ============================================================================
// gb.contracts : message_catalog — 消息编号清单与路由校验（MessageCatalog）
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <set>
#include <vector>

export module gb.contracts : message_catalog;
import gb.base.config;
import gb.base.misc;
export {
// ============================================================================
// contracts/message_catalog.h — 消息编号清单（唯一事实来源的 C++ 视图）
//
// 与 resource/config/message_ids.yml、Go 侧 internal/common/msgids 语义一致：
//   type = segment * message_stride + index
// 职责单一：加载 + 校验 + 查询编号、段位、黑名单、protected、段位路由；不碰网络、不碰业务。
// 清单本身就是唯一事实源：每条消息的 transport / app / subject / group_scoped 即路由规则，
// 不再由 config.yml 的 message_routes 重复登记。ValidateRoutes 只做清单自校验，
// 需要核对服务名时由调用方传入 service_types 的名称集合，本模块不依赖 ConfigLoader。
// ============================================================================

namespace gb::net
{

struct MessageEntry
{
    uint32_t    type{0};
    int         segment{0};
    int         index{0};
    std::string name;
    std::string proto;
    std::string transport; ///< internal / tcp / nats / direct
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

    const std::vector<MessageEntry>& Entries() const { return entries_; }
    const MessageEntry* Find(uint32_t type) const;
    const MessageEntry* FindByName(const std::string& name) const;

    /// type 所属段位；stride 未加载时返回 -1。
    int SegmentOf(uint32_t type) const;

    /// 清单自校验（替代原来「清单 vs message_routes 两边比对」）：
    ///   ① segment >= internal_segment_max 的跨进程条目（跳过 deprecated 墓碑）
    ///      transport 必须为 tcp/nats/direct、app 非空、nats 必须有 subject；
    ///      direct 表示客户端直连目标服务（gate 不转发），subject 必须为空；
    ///   ② 同一段位内所有条目的 transport/app/subject/group_scoped 必须一致
    ///      （段位级路由规则才能唯一，网关按 type 查表才不会自相矛盾）；
    ///   ③ known_apps 非空时，app 必须在 config.yml 的 service_types 登记。
    /// internal_segment_max 为「进程内段位上界」（不含），默认 4（0..3）。
    bool ValidateRoutes(const std::set<std::string>& known_apps,
                        std::string& err, int internal_segment_max = 4) const;

    /// 应用黑名单（单编号 / 整段）。命中 protected 编号或其所在段直接失败。
    bool ApplyBlacklist(const std::set<uint32_t>& types,
                        const std::set<int>& segments, std::string& err);

    bool IsBlacklisted(uint32_t type) const;
    bool IsProtected(uint32_t type) const;
    const std::set<int>& BlacklistedSegments() const { return blacklist_segments_; }

private:
    int                    stride_{0};
    std::vector<MessageEntry> entries_;
    std::map<uint32_t, std::size_t> by_type_;
    std::map<std::string, std::size_t> by_name_;
    std::set<uint32_t>     protected_;
    std::set<uint32_t>     blacklist_types_;
    std::set<int>          blacklist_segments_;
};

} // namespace gb::net
} // export
