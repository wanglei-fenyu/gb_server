// ============================================================================
// gb.net.stream : flow_control — FlowController 流控
// ============================================================================
module;
#include <atomic>
#include <memory>

export module gb.net.stream : flow_control;
import gb.base.buffer;
import gb.base.define;
import gb.net.base;
export {
namespace gb
{

/**
 * 流量控制
 */

class FlowController
{
public:
    FlowController(bool read_no_limit, int read_quota, bool write_no_limit, int write_quota);
    ~FlowController();


    // 重置读取配额。
    // @param read_no_limit 如果设置为true，则没有限制。
    // @param quota         新的配额，仅当read_no_limit为false时有效。
    void reset_read_quota(bool read_no_limit, int quota);

    // 暂停读取（背压）。保存当前配额配置，将读取配额归零并置 no_limit=false：
    // acquire_read_quota 恒失败 → 在途读完成后停读。
    // 暂停期间 recharge_read_quota 无效（不会把配额充正复活）。
    // 与 resume_read 成对使用，恢复时还原暂停前的配额配置。
    void pause_read();

    // 恢复读取（背压解除）。还原 pause_read 保存的配额配置。
    void resume_read();

    // 读取是否处于暂停状态（背压停读中）。
    bool is_read_paused() const;

    // 充值读取配额。
    // @param quota 要充值的配额。
    void recharge_read_quota(int quota);


    // 重置写入配额。
    // @param write_no_limit 如果设置为true，则没有限制。
    // @param quota          新的配额，仅当write_no_limit为false时有效。
    void reset_write_quota(bool write_no_limit, int quota);


    // 充值写入配额。
    // @param quota 要充值的配额。
    void recharge_write_quota(int quota);


    // 检查是否有更多的读取配额。
    bool has_read_quota() const;

	// 检查是否有更多的写入配额。
    bool has_write_quota() const;


    // 获取一些读取配额。
    // @param quota 期望获取的配额。
    // @return >0  如果获取成功。
    // @return <=0 如果获取失败，返回值可用作序列号，以便对触发顺序进行排序：越接近零，触发越早。
    int acquire_read_quota(int quota);

    // 获取一些写入配额。
    // @param quota 期望获取的配额。
    // @return >0  如果获取成功。
    // @return <=0 如果获取失败，返回值可用作序列号，以便对触发顺序进行排序：越接近零，触发越早。
    int acquire_write_quota(int quota);

private:
    bool             _read_no_limit;
    std::atomic<int> _read_quota;

    bool             _write_no_limit;
    std::atomic<int> _write_quota;

    // 背压暂停读：暂停期间 acquire 恒失败、recharge 无效
    bool _read_paused{false};
    // pause_read 时保存的原配额配置，resume_read 还原
    bool _saved_read_no_limit{true};
    int  _saved_read_quota{-1};

    FlowController(const FlowController&) = delete;
    FlowController& operator=(const FlowController&) = delete;
};


using FlowControllerPtr = std::shared_ptr<FlowController>;
}
} // export
