#include "gb_base_prelude.h"
import gb.base.config;
import gb.base.misc;

#pragma once
#include <map>
#include <string>
#include <utility>

// 连续枚举：数值即端口分块槽位，port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
enum APP_TYPE
{
    APP_None = 0,
    APP_DB = 1,
    APP_GAME = 2,
    APP_SCENE = 3,
    APP_GATEWAY = 4,
    APP_LOGIN = 5,
    APP_MAIL = 6,
    APP_CHAT = 7,
    APP_MAX = APP_CHAT,
};


class AppTypeMgr : public Singleton<AppTypeMgr>
{
public:
    AppTypeMgr();
	std::string GetAppName(APP_TYPE appType);
    std::pair<std::string, std::string> GetServerIpPort(
        APP_TYPE app_type = APP_None,
        gb::config::EndpointKind kind = gb::config::EndpointKind::Tcp);

    /// 按 (app_type, kind, 当前实例号) 从 config.yml 端口表取 endpoint。
    /// 失败返回 false 并把原因写入 err（含 yml 路径 / 端点信息）。
    bool TryGetServerIpPort(APP_TYPE app_type,
                            gb::config::EndpointKind kind,
                            std::pair<std::string, std::string>& out,
                            std::string& err);

	/// 当前进程的 APP_TYPE 是否为已登记类型（1..APP_MAX）。
	static bool IsValidAppType(int value);

private:
	std::map<APP_TYPE, std::string> _names;
};
