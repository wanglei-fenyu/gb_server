#include "test_common.h"
#include "middleware/nats/nats_manager.h"

using namespace unit_test;
using namespace gb;

// =====================================================================
// NATS 中间件测试：C++ API + Lua 接口
//
// 线程模型（已核对 nats_manager.cpp）：
//   - Subscribe / AsyncRequest / GenInbox 从测试线程调用时，
//     GetCurWorker() 返回 main worker（InitMainWorker 在 main 线程
//     设置了 tl_current_worker），回调经 PostToWorker(0) 投递到
//     main_worker 队列，由 WaitWorkerFlag 轮询 ProcessFrame 驱动。
//   - RequestRaw 超时定时器注册在 main worker 的 TimerManager，
//     ProcessFrame 内 TimerManager::Update 触发。
// =====================================================================

// ── C++ API ──────────────────────────────────────────────────────────

TEST_CASE("NATS C++ API", "[nats][middleware]")
{
    auto& env = TestEnv::Instance();
    env.EnsureReady();

    auto* mgr = NatsManager::Instance();
    REQUIRE(mgr->Connect(kNatsUrl) == 0);
    REQUIRE(mgr->IsConnected());

    SECTION("publish / subscribe 原始字节 + Meta 往返")
    {
        std::atomic<bool> got{false};
        std::string       got_body;
        Meta              got_meta{};

        mgr->Subscribe("unit_test.nats.cpp.basic",
            [&](const Meta& meta, const std::vector<uint8_t>& body, const std::string& /*reply_to*/)
            {
                got_meta = meta;
                got_body.assign(body.begin(), body.end());
                got.store(true, std::memory_order_release);
            });

        Meta meta{};
        meta.user_unique_id = 12345;
        meta.type           = 10001;
        std::vector<uint8_t> data{'h', 'e', 'l', 'l', 'o', '_', 'c', 'p', 'p'};
        mgr->Publish("unit_test.nats.cpp.basic", meta, data);

        REQUIRE(WaitWorkerFlag(env.worker, got, 5000));
        REQUIRE(got_body == "hello_cpp");
        REQUIRE(got_meta.user_unique_id == 12345);
        REQUIRE(got_meta.type == 10001);
    }

    SECTION("variadic Publish (msgpack) + 订阅回调收到打包值")
    {
        std::atomic<bool> got{false};
        std::vector<uint8_t> got_body;

        mgr->Subscribe("unit_test.nats.cpp.msgpack",
            [&](const Meta&, const std::vector<uint8_t>& body, const std::string&)
            {
                got_body = body;
                got.store(true, std::memory_order_release);
            });

        Meta meta{};
        meta.type = 20002;
        mgr->Publish("unit_test.nats.cpp.msgpack", meta, 42, std::string("packed"));

        REQUIRE(WaitWorkerFlag(env.worker, got, 5000));
        REQUIRE_FALSE(got_body.empty());
    }

    SECTION("request / reply")
    {
        std::atomic<bool> replied{false};

        // 响应端：收到请求后向 reply_to 回包
        mgr->Subscribe("unit_test.nats.cpp.req",
            [&](const Meta& meta, const std::vector<uint8_t>& body, const std::string& reply_to)
            {
                if (reply_to.empty())
                    return;
                std::string req_body(body.begin(), body.end());
                std::vector<uint8_t> resp(req_body.begin(), req_body.end());
                mgr->Reply(reply_to, meta, resp);
                replied.store(true, std::memory_order_release);
            });

        std::atomic<bool> got{false};
        std::string       got_body;
        Meta              req_meta{};
        req_meta.type = 10001;
        std::vector<uint8_t> data{'p', 'i', 'n', 'g'};
        mgr->AsyncRequest("unit_test.nats.cpp.req", req_meta, data,
            [&](int err, std::vector<uint8_t> body)
            {
                got = (err == NatsError::OK);
                got_body.assign(body.begin(), body.end());
            },
            std::chrono::seconds(3));

        REQUIRE(WaitWorkerFlag(env.worker, got, 5000));
        REQUIRE(got_body == "ping");
    }

    SECTION("AsyncRequest 超时（无响应端）")
    {
        std::atomic<bool> got{false};
        int               got_err{0};

        Meta meta{};
        std::vector<uint8_t> data{'x'};
        mgr->AsyncRequest("unit_test.nats.cpp.no_reply", meta, data,
            [&](int err, std::vector<uint8_t>)
            {
                got_err = err;
                got.store(true, std::memory_order_release);
            },
            std::chrono::milliseconds(500));

        REQUIRE(WaitWorkerFlag(env.worker, got, 5000));
        // 现代 NATS 服务器对无响应端的 subject 会立即回 "503 No Responders"
        // 状态消息（→ NoResponders）；不支持该特性的服务器则等待超时（→ Timeout）
        REQUIRE((got_err == NatsError::Timeout ||
                 got_err == NatsError::NoResponders));
    }

    mgr->Disconnect();
    REQUIRE_FALSE(mgr->IsConnected());
}

// ── Lua 接口 ─────────────────────────────────────────────────────────

TEST_CASE("NATS Lua interface", "[nats][middleware][lua]")
{
    load_lua_script("nats_test.lua");

    run_lua_test("nats connect", "test_nats_connect", "nats_state", 5000);
    run_lua_test("nats publish_subscribe", "test_nats_publish_subscribe", "nats_state", 8000);
    run_lua_test("nats request_reply", "test_nats_request_reply", "nats_state", 8000);
    run_lua_test("nats await", "test_nats_await", "nats_state", 8000);
}
