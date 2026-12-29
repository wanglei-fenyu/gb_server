// ============================================================================
// gb.base.trace — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：observability/trace.h
// ============================================================================
module;
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

export module gb.base.trace;
export {
// 请求级 trace_id 上下文（线程本地）与日志前缀辅助。
//
// 设计：
//   - 生成：16 字节密码学随机数 → 32 位小写 hex；
//   - 传播：
//       HTTP  请求头/响应头 X-Trace-Id（服务端读取并回写，客户端自动附带当前值）；
//       NATS  消息头 X-Trace-Id（发布时自动附带，订阅/收件箱回调时还原上下文）；
//       RPC    响应/超时/取消回调由 RpcCall 还原（响应帧优先用 Meta 里的 trace）；
//       异步  通过 WrapCallback 在提交时捕获、回调执行时还原（Redis/PG 中间件内置）。
//   - 日志：LOG_* 宏在 trace 上下文非空时自动加 "tid=<id>| " 前缀；
//           无上下文时不加前缀，保持历史日志格式不变。

namespace gb::trace
{

/// trace_id 固定长度（16 字节随机数的十六进制表示）。
inline constexpr std::size_t kTraceIdLength = 32;

/// HTTP / NATS 传播使用的头名称。
inline constexpr const char* kHeaderName = "X-Trace-Id";

/// 生成新的 trace_id（32 位小写十六进制）。
std::string Generate();

/// 是否为合法 trace_id：长度 16..32，且全为十六进制字符（大小写均可）。
bool IsValid(std::string_view id);

/// 合法则归一化为小写返回；非法（空、含空白/换行、非 hex、超长）则生成新的。
std::string NormalizeOrGenerate(std::string_view incoming);

/// 当前线程的 trace_id；无上下文时返回空串。
const std::string& Current();

/// 当前线程是否存在 trace 上下文。
bool HasCurrent();

/// 直接设置当前线程 trace_id（空串等价于清除）。
void SetCurrent(std::string id);

/// 清除当前线程 trace_id。
void Clear();

/// RAII 作用域：构造时设置 trace_id，析构时恢复进入前的值（支持嵌套）。
class ScopedTrace
{
public:
    explicit ScopedTrace(const std::string& id);
    explicit ScopedTrace(std::string&& id);
    ~ScopedTrace();

    ScopedTrace(const ScopedTrace&) = delete;
    ScopedTrace& operator=(const ScopedTrace&) = delete;

private:
    std::string previous_;
};

/// 仅当 id 非空时建立 trace 作用域；为空则完全保持当前线程上下文不变。
/// 用于跨线程还原「可选」trace_id（RPC 超时/取消无响应帧）。
class ScopedTraceOptional
{
public:
    explicit ScopedTraceOptional(std::string id);
    ~ScopedTraceOptional();

    ScopedTraceOptional(const ScopedTraceOptional&) = delete;
    ScopedTraceOptional& operator=(const ScopedTraceOptional&) = delete;

private:
    std::string previous_;
    bool        active_{false};
};

/// 把回调包装为“在提交线程捕获当前 trace_id、在执行线程还原”的版本。
/// 适用于跨线程/异步边界：Redis/PG 回调、网络投递、定时器等。
/// 若传入空的 std::function，原样返回空 function。
template <typename T>
struct IsStdFunction : std::false_type
{
};

template <typename R, typename... A>
struct IsStdFunction<std::function<R(A...)>> : std::true_type
{
};

template <typename Fn>
auto WrapCallback(Fn&& fn)
{
    using FnType = std::decay_t<Fn>;
    if constexpr (IsStdFunction<FnType>::value)
    {
        if (!fn)
            return FnType{};
    }
    return FnType([id = std::string(Current()), f = std::forward<Fn>(fn)](auto&&... args) mutable -> decltype(auto) {
        ScopedTrace guard(id);
        return std::invoke(f, std::forward<decltype(args)>(args)...);
    });
}

} // namespace gb::trace
} // export
