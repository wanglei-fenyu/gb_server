#include "gb_base_prelude.h"
import gb.base.log;

// 发布与回复：原始字节 / protobuf 载荷。
#include "nats_manager_internal.h"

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

    natsStatus s = detail::PublishMessage(conn_, subject, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Publish '{}' failed: {}", subject,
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

    natsStatus s = detail::PublishMessage(conn_, subject, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Publish proto '{}' failed: {}", subject,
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
    natsStatus s = detail::PublishMessage(conn_, reply_to, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Reply to '{}' failed: {}", reply_to,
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

    natsStatus s = detail::PublishMessage(conn_, reply_to, {}, payload);

    if (s != NATS_OK)
        gb::log::Error(std::source_location::current(), "[NatsManager] Reply proto to '{}' failed: {}", reply_to,
                  natsStatus_GetText(s));
}

}
