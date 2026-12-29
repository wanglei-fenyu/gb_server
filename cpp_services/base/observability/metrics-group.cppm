// ============================================================================
// gb.base.metrics : group — MetricGroup 指标分组基类
// ============================================================================
module;
#include <string_view>

export module gb.base.metrics : group;
import :core;
export {
// 指标分组基类：统一持有 Registry 引用，并负责登记本组的 # HELP 文本。
//   - 默认指向进程全局 Registry::Instance()；
//   - 单测可传入隔离的 Registry 实例，避免全局状态互相污染；
//   - 指标名、HELP、写入语义全部收敛在对应的分组类里，业务逻辑不再出现裸字符串。


namespace gb::metrics
{

class MetricGroup
{
public:
    explicit MetricGroup(Registry& reg = Registry::Instance()) : reg_(reg) {}

protected:
    void Help(std::string_view name, std::string_view text) const { reg_.SetHelp(name, text); }

    Registry& reg_;
};

} // namespace gb::metrics
} // export
