#include "types.h"
#include "misc/config_loader.h"
#include "log/log.h"

AppTypeMgr::AppTypeMgr()
{
	_names.insert(std::make_pair(APP_TYPE::APP_Global, "global"));

	_names.insert(std::make_pair(APP_TYPE::APP_DB_MGR, "dbmgr"));

	_names.insert(std::make_pair(APP_TYPE::APP_GAME_MGR, "gamemgr"));
	_names.insert(std::make_pair(APP_TYPE::APP_SPACE_MGR, "spacemgr"));

	_names.insert(std::make_pair(APP_TYPE::APP_APPMGR, "appmgr"));

	_names.insert(std::make_pair(APP_TYPE::APP_LOGIN, "login"));
	_names.insert(std::make_pair(APP_TYPE::APP_GAME, "game"));
	_names.insert(std::make_pair(APP_TYPE::APP_SPACE, "space"));
	_names.insert(std::make_pair(APP_TYPE::APP_ROBOT, "robot"));
	_names.insert(std::make_pair(APP_TYPE::APP_GATEWAY, "gateway"));

	_names.insert(std::make_pair(APP_TYPE::APP_ALL, "all"));
}

std::string AppTypeMgr::GetAppName(const APP_TYPE appType)
{
	const auto iter = _names.find(appType);
	if (iter == _names.end())
		return "";

	return iter->second;
}

std::pair<std::string, std::string> AppTypeMgr::GetServerIpPort(APP_TYPE app_type,
                                                                gb::config::EndpointKind kind)
{
	std::pair<std::string, std::string> out;
	std::string err;
	if (!TryGetServerIpPort(app_type, kind, out, err))
		return { "", "" };
	return out;
}

bool AppTypeMgr::IsValidAppType(int value)
{
	return value > 0 && (value & ~static_cast<int>(APP_ALL)) == 0;
}

bool AppTypeMgr::TryGetServerIpPort(APP_TYPE app_type,
                                    gb::config::EndpointKind kind,
                                    std::pair<std::string, std::string>& out,
                                    std::string& err)
{
	out = { "", "" };
	auto* loader = gb::config::ConfigLoader::Instance();
	if (!loader->Load(err))
	{
		LOG_ERROR("[Config] {}", err);
		return false;
	}

	std::string ip;
	uint16_t    port = 0;
	if (!loader->GetEndpoint(static_cast<int>(app_type), kind, loader->InstanceId(), ip, port, err))
	{
		LOG_ERROR("[Config] {}", err);
		return false;
	}
	if (ip.empty() || port == 0)
	{
		err = "config.yml: 端点 " + GetAppName(app_type) + "/" +
		      gb::config::EndpointKindName(kind) + " 的 ip 或端口为空";
		LOG_ERROR("[Config] {}", err);
		return false;
	}
	out = { ip, std::to_string(port) };
	return true;
}
