// ============================================================================
// gb.net.http : lock — spin_loop_pause 与 ScopeRunner/SharedLock
// ============================================================================
module;
#include <atomic>
#include <memory>
#ifdef __SSE2__
#include <emmintrin.h>
#elif defined(_MSC_VER) && _MSC_VER >= 1800 && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#else
#endif
#include <algorithm>

export module gb.net.http : lock;
import gb.base.buffer;
import gb.base.trace;
import gb.net.base;
export {
#ifdef __SSE2__
namespace gb::http {
  inline void spin_loop_pause() noexcept { _mm_pause(); }
} // namespace gb::http
// TODO: 需要验证以下检查是否正确：
#elif defined(_MSC_VER) && _MSC_VER >= 1800 && (defined(_M_X64) || defined(_M_IX86))
namespace gb::http {
  inline void spin_loop_pause() noexcept { _mm_pause(); }
} // namespace gb::http
#else
namespace gb::http {
  inline void spin_loop_pause() noexcept {}
} // namespace gb::http
#endif

namespace gb::http {
  /// 使得无需停止 asio::io_context 即可取消 Asio 处理器等
  class ScopeRunner {
    /// 作用域计数，若作用域被取消则置为 -1
    std::atomic<long> count;

  public:
    class SharedLock {
      friend class ScopeRunner;
      std::atomic<long> &count;
      SharedLock(std::atomic<long> &count) noexcept : count(count) {}
      SharedLock &operator=(const SharedLock &) = delete;
      SharedLock(const SharedLock &) = delete;

    public:
      ~SharedLock() noexcept {
        count.fetch_sub(1);
      }
    };

    ScopeRunner() noexcept : count(0) {}

    /// 若应退出作用域则返回 nullptr，否则返回共享锁
    std::unique_ptr<SharedLock> continue_lock() noexcept {
      long expected = count;
      while(expected >= 0 && !count.compare_exchange_weak(expected, expected + 1))
        spin_loop_pause();

      if(expected < 0)
        return nullptr;
      else
        return std::unique_ptr<SharedLock>(new SharedLock(count));
    }

    /// 阻塞直到所有共享锁释放，然后阻止新的共享锁
    void stop() noexcept {
      long expected = 0;
      while(!count.compare_exchange_weak(expected, -1)) {
        if(expected < 0)
          return;
        expected = 0;
        spin_loop_pause();
      }
    }
  };
} // namespace gb::http
} // export
