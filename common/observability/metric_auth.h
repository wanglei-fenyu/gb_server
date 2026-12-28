#pragma once
// 认证指标（db_server 的 HTTP 与 NATS 入口共用一份实例）。
#include "observability/metric_group.h"

namespace gb::metrics
{

class AuthMetrics : public MetricGroup
{
public:
    AuthMetrics() : AuthMetrics(Registry::Instance()) {}
    explicit AuthMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_auth_login_success_total", "Total successful logins.");
        Help("gb_auth_login_failed_total", "Total failed login attempts.");
        Help("gb_auth_register_total", "Total successful user registrations.");
        Help("gb_auth_session_issued_total", "Total session tokens issued.");
        Help("gb_auth_rate_limited_total", "Total auth requests rejected by rate limiter.");
    }

    void OnLoginSuccess() const { reg_.Inc("gb_auth_login_success_total"); }
    void OnLoginFailed() const { reg_.Inc("gb_auth_login_failed_total"); }
    void OnRegistered() const { reg_.Inc("gb_auth_register_total"); }
    void OnSessionIssued() const { reg_.Inc("gb_auth_session_issued_total"); }
    void OnRateLimited() const { reg_.Inc("gb_auth_rate_limited_total"); }
};

} // namespace gb::metrics
