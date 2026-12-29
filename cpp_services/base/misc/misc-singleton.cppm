// ============================================================================
// gb.base.misc : singleton — 线程安全 Meyer's Singleton
// ============================================================================
export module gb.base.misc : singleton;
export {
/// 线程安全的 Meyer's Singleton。
/// - C++11 起函数局部静态初始化是线程安全的。
/// - 不使用 inline static 成员，避免 MSVC selectany 问题。
/// - 实例在程序退出时自动析构（reverse order）。
template <typename T>
class Singleton
{
public:
    static T* Instance()
    {
        static T instance;
        return &instance;
    }

protected:
    Singleton() = default;
    // 非虚：避免派生类在导入方 TU 被模板实例化出 weak deleting destructor，
    // 与模块内生成的带模块标记符号冲突（MSVC 模块构建 LNK1227）。
    ~Singleton() = default;
    Singleton(const Singleton&) = delete;
    Singleton& operator=(const Singleton&) = delete;
};
} // export
