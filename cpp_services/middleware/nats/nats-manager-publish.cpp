module;

#include <source_location>
#include <string>
#include <vector>
#include <cstdint>
#include <nats/nats.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <array>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <tuple>
#include <type_traits>
#include <async_simple/coro/FutureAwaiter.h>
#include <cstring>
module gb.middleware.nats;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.msgpack;
import gb.base.timer;
import gb.base.trace;
import gb.net.io;
// 发布与回复：原始字节 / protobuf 载荷。

namespace gb {// ── 发布 ──────────────────────────────────────────────────────────

void NatsManager::Publish(const std::string&       subject,
                          const Meta&              meta,
                          const std::vector<uint8_t>& data)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] Publish while disconnected, dropping");
        gb::metrics::Metrics::Instance().Nats().OnDropped();
        return;
    }

    auto payload = detail::BuildPayload(meta, data);

    // 业务层传入逻辑 subject（如 db.req），线上统一前置 <cluster>.；_INBOX 原样透传。
    const std::string wire_subject = gb::config::ClusterSubject(subject);
    natsStatus s = detail::PublishMessage(conn_, wire_subject, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Publish '{}' failed: {}", wire_subject,
                  natsStatus_GetText(s));
}

void NatsManager::Publish(const std::string&       subject,
                           const Meta&              meta,
                           const google::protobuf::Message& msg)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] Publish while disconnected, dropping");
        gb::metrics::Metrics::Instance().Nats().OnDropped();
        return;
    }

    std::string proto_data;
    if (!msg.SerializeToString(&proto_data))
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] Publish proto serialization failed");
        return;
    }
    std::vector<uint8_t> body(proto_data.begin(), proto_data.end());
    auto payload = detail::BuildPayload(meta, body);

    const std::string wire_subject = gb::config::ClusterSubject(subject);
    natsStatus s = detail::PublishMessage(conn_, wire_subject, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Publish proto '{}' failed: {}", wire_subject,
                  natsStatus_GetText(s));
}

// ── 回复 ────────────────────────────────────────────────────────────

void NatsManager::Reply(const std::string&       reply_to,
                        const Meta&              meta,
                        const std::vector<uint8_t>& data)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] Reply while disconnected");
        return;
    }

    auto payload = detail::BuildPayload(meta, data);
    // reply_to 通常是 _INBOX（原样透传）；普通 subject 同样按逻辑名处理。
    const std::string wire_reply = gb::config::ClusterSubject(reply_to);
    natsStatus s = detail::PublishMessage(conn_, wire_reply, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Reply to '{}' failed: {}", wire_reply,
                  natsStatus_GetText(s));
}

void NatsManager::Reply(const std::string&       reply_to,
                         const Meta&              meta,
                         const google::protobuf::Message& msg)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] Reply while disconnected");
        return;
    }

    std::string proto_data;
    if (!msg.SerializeToString(&proto_data))
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] Reply proto serialization failed");
        return;
    }
    std::vector<uint8_t> body(proto_data.begin(), proto_data.end());
    auto payload = detail::BuildPayload(meta, body);

    const std::string wire_reply = gb::config::ClusterSubject(reply_to);
    natsStatus s = detail::PublishMessage(conn_, wire_reply, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Reply proto to '{}' failed: {}", wire_reply,
                  natsStatus_GetText(s));
}

}
