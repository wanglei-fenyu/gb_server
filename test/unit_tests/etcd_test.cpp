#include "test_common.h"
#include "middleware/etcd/etcd_manager.h"

using namespace unit_test;
using namespace gb;

// =====================================================================
// ETCD 中间件测试：C++ API + Lua 接口
//
// 线程模型（已核对 etcd_manager.cpp）：
//   - KV/租约 Async* 回调：RunOp 经 EtcdManager 自有线程池（op_pool_，
//     2 线程，不使用全局 ThreadPoolScheduler）执行阻塞 gRPC，完成后
//     回投 Worker 线程触发回调 → 用原子标志同步
//     （WaitWorkerFlag 同时无害地泵 ProcessFrame）。
//   - Watch 回调：投递到发起 Watch 的 Worker（测试线程 → main worker）
//     帧循环，由 WaitWorkerFlag 轮询 ProcessFrame 驱动。
//   - 错误码：0=OK，100=KeyNotFound，105=KeyAlreadyExists。
// =====================================================================

// ── C++ API ──────────────────────────────────────────────────────────

TEST_CASE("ETCD C++ API", "[etcd][middleware]")
{
    auto& env = TestEnv::Instance();
    env.EnsureReady();

    auto* mgr = EtcdManager::Instance();
    REQUIRE(mgr->Connect(kEtcdUrl) == 0);
    REQUIRE(mgr->IsConnected());

    SECTION("Put / Get 往返")
    {
        const std::string key = "/unit_test/etcd/cpp/kv";
        const std::string val = "cpp_v1";

        std::atomic<bool> put_done{false};
        int               put_err{-1};
        mgr->AsyncPut(key, val, [&](int err) { put_err = err; put_done.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, put_done, 8000));
        REQUIRE(put_err == EtcdError::OK);

        std::atomic<bool> get_done{false};
        int               get_err{-1};
        std::string       got;
        mgr->AsyncGet(key, [&](int err, std::string v) {
            get_err = err; got = std::move(v); get_done.store(true, std::memory_order_release);
        });
        REQUIRE(WaitWorkerFlag(env.worker, get_done, 8000));
        REQUIRE(get_err == EtcdError::OK);
        REQUIRE(got == val);
    }

    SECTION("Add：新键成功，重复键返回 KeyAlreadyExists")
    {
        const std::string key = "/unit_test/etcd/cpp/add";

        // 先清理
        std::atomic<bool> rm_done{false};
        mgr->AsyncRm(key, [&](int) { rm_done.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, rm_done, 8000));

        std::atomic<bool> add1_done{false};
        int               add1_err{-1};
        mgr->AsyncAdd(key, "first", [&](int err) { add1_err = err; add1_done.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, add1_done, 8000));
        REQUIRE(add1_err == EtcdError::OK);

        std::atomic<bool> add2_done{false};
        int               add2_err{-1};
        mgr->AsyncAdd(key, "second", [&](int err) { add2_err = err; add2_done.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, add2_done, 8000));
        REQUIRE(add2_err == EtcdError::KeyAlreadyExists);
    }

    SECTION("Modify / Get / Ls / Rm")
    {
        const std::string key = "/unit_test/etcd/cpp/mg";
        const std::string key2 = "/unit_test/etcd/cpp/mg/child";

        std::atomic<bool> d1{false};
        mgr->AsyncRm(key, [&](int) { d1.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, d1, 8000));

        std::atomic<bool> d2{false};
        int               put_err{-1};
        mgr->AsyncPut(key, "v0", [&](int err) { put_err = err; d2.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, d2, 8000));
        REQUIRE(put_err == EtcdError::OK);

        std::atomic<bool> d3{false};
        int               mod_err{-1};
        mgr->AsyncModify(key, "v1", [&](int err) { mod_err = err; d3.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, d3, 8000));
        REQUIRE(mod_err == EtcdError::OK);

        std::atomic<bool> d4{false};
        std::string       got;
        mgr->AsyncGet(key, [&](int err, std::string v) {
            REQUIRE(err == EtcdError::OK); got = std::move(v); d4.store(true, std::memory_order_release);
        });
        REQUIRE(WaitWorkerFlag(env.worker, d4, 8000));
        REQUIRE(got == "v1");

        std::atomic<bool> d5{false};
        int               ls_err{-1};
        std::vector<std::string> keys;
        mgr->AsyncLs("/unit_test/etcd/cpp", [&](int err, std::vector<std::string> k) {
            ls_err = err; keys = std::move(k); d5.store(true, std::memory_order_release);
        });
        REQUIRE(WaitWorkerFlag(env.worker, d5, 8000));
        REQUIRE(ls_err == EtcdError::OK);
        REQUIRE(std::find(keys.begin(), keys.end(), key) != keys.end());

        std::atomic<bool> d6{false};
        int               rm_err{-1};
        mgr->AsyncRm(key, [&](int err) { rm_err = err; d6.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, d6, 8000));
        REQUIRE(rm_err == EtcdError::OK);

        // 删除不存在的键 → KeyNotFound
        std::atomic<bool> d7{false};
        int               rm2_err{-1};
        mgr->AsyncRm(key, [&](int err) { rm2_err = err; d7.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, d7, 8000));
        REQUIRE(rm2_err == EtcdError::KeyNotFound);
    }

    SECTION("LeaseGrant / LeaseRevoke")
    {
        std::atomic<bool>      grant_done{false};
        EtcdManager::LeaseGrantResult grant;
        mgr->AsyncLeaseGrant(60, [&](EtcdManager::LeaseGrantResult r) {
            grant = r; grant_done.store(true, std::memory_order_release);
        });
        REQUIRE(WaitWorkerFlag(env.worker, grant_done, 8000));
        REQUIRE(grant.error_code == EtcdError::OK);
        REQUIRE(grant.lease_id > 0);
        REQUIRE(grant.ttl > 0);

        std::atomic<bool> revoke_done{false};
        int               revoke_err{-1};
        mgr->AsyncLeaseRevoke(grant.lease_id, [&](int err) {
            revoke_err = err; revoke_done.store(true, std::memory_order_release);
        });
        REQUIRE(WaitWorkerFlag(env.worker, revoke_done, 8000));
        REQUIRE(revoke_err == EtcdError::OK);
    }

    SECTION("Watch 收到 Put 事件")
    {
        const std::string key = "/unit_test/etcd/cpp/watch";

        std::atomic<bool> rm_done{false};
        mgr->AsyncRm(key, [&](int) { rm_done.store(true, std::memory_order_release); });
        REQUIRE(WaitWorkerFlag(env.worker, rm_done, 8000));

        std::atomic<bool> ev_done{false};
        int               ev_err{-1};
        std::vector<EtcdWatchEvent> evs;
        auto watch_id = mgr->Watch(key, false, [&](int64_t /*id*/, int err, const std::vector<EtcdWatchEvent>& events) {
            ev_err = err;
            evs    = events;
            ev_done.store(true, std::memory_order_release);
        });
        REQUIRE(watch_id > 0);

        std::atomic<bool> put_done{false};
        int               put_err{-1};
        mgr->AsyncPut(key, "watch_val", [&](int err) {
            put_err = err; put_done.store(true, std::memory_order_release);
        });
        REQUIRE(WaitWorkerFlag(env.worker, put_done, 8000));
        REQUIRE(put_err == EtcdError::OK);

        REQUIRE(WaitWorkerFlag(env.worker, ev_done, 8000));
        REQUIRE(ev_err == 0);
        REQUIRE_FALSE(evs.empty());
        REQUIRE(evs[0].type == EtcdEventType::Put);
        REQUIRE(evs[0].key == key);
        REQUIRE(evs[0].value == "watch_val");

        mgr->CancelWatch(watch_id);
    }

    mgr->Disconnect();
    REQUIRE_FALSE(mgr->IsConnected());
}

// ── Lua 接口 ─────────────────────────────────────────────────────────

TEST_CASE("ETCD Lua interface", "[etcd][middleware][lua]")
{
    load_lua_script("etcd_test.lua");

    run_lua_test("etcd connect", "test_etcd_connect", "etcd_state", 5000);
    run_lua_test("etcd kv", "test_etcd_kv", "etcd_state", 8000);
    run_lua_test("etcd add", "test_etcd_add", "etcd_state", 8000);
    run_lua_test("etcd ls", "test_etcd_ls", "etcd_state", 8000);
    run_lua_test("etcd lease", "test_etcd_lease", "etcd_state", 8000);
    run_lua_test("etcd watch", "test_etcd_watch", "etcd_state", 8000);
    run_lua_test("etcd await", "test_etcd_await", "etcd_state", 8000);
}
