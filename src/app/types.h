#pragma once
#include <map>
#include <string>
#include <utility>
#include "misc/config_loader.h"
#include "misc/singleton.h"

enum APP_TYPE
{
    // APP_Global 和 APP_None 值相同， APP_Global 只用于读取配置
    APP_None = 0,
    APP_Global = 0,

    APP_DB_MGR = 1,
    APP_GAME_MGR = 1 << 1,
    APP_SPACE_MGR = 1 << 2,

    APP_LOGIN = 1 << 3,
    APP_GAME = 1 << 4,
    APP_SPACE = 1 << 5,
    APP_ROBOT = 1 << 6,
    APP_GATEWAY = 1 << 7,

    APP_APPMGR = APP_GAME_MGR | APP_SPACE_MGR,

    APP_ALL = APP_DB_MGR | APP_GAME_MGR | APP_SPACE_MGR | APP_LOGIN | APP_GAME | APP_SPACE | APP_GATEWAY,
};


class AppTypeMgr : public Singleton<AppTypeMgr>
{
public:
    AppTypeMgr();
	std::string GetAppName(APP_TYPE appType);
    std::pair<std::string, std::string> GetServerIpPort(
        APP_TYPE app_type = APP_Global,
        gb::config::EndpointKind kind = gb::config::EndpointKind::Tcp);

    /// 按 (app_type, kind, 当前实例号) 从 config.yml 端口表取 endpoint。
    /// 失败返回 false 并把原因写入 err（含 yml 路径 / 端点信息）。
    bool TryGetServerIpPort(APP_TYPE app_type,
                            gb::config::EndpointKind kind,
                            std::pair<std::string, std::string>& out,
                            std::string& err);

	/// 当前进程的 APP_TYPE 是否为已知合法类型（非 0 且仅含合法位）。
	static bool IsValidAppType(int value);

private:
	std::map<APP_TYPE, std::string> _names;
};
