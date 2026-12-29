module;

#include <source_location>
#include <string>
#include <utility>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <map>
#include <set>
#include <vector>
module gb.contracts;
import gb.base.config;
import gb.base.log;
import gb.base.misc;
AppTypeMgr::AppTypeMgr()
{
	_names.insert(std::make_pair(APP_DB, "db"));
	_names.insert(std::make_pair(APP_GAME, "game"));
	_names.insert(std::make_pair(APP_SCENE, "scene"));
	_names.insert(std::make_pair(APP_GATEWAY, "gateway"));
	_names.insert(std::make_pair(APP_LOGIN, "login"));
	_names.insert(std::make_pair(APP_MAIL, "mail"));
	_names.insert(std::make_pair(APP_CHAT, "chat"));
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
	return value > APP_None && value <= APP_MAX;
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
		gb::log::Error(std::source_location::current(), "[Config] {}", err);
		return false;
	}

	std::string ip;
	uint16_t    port = 0;
	if (!loader->GetEndpoint(static_cast<int>(app_type), kind, loader->InstanceId(), ip, port, err))
	{
		gb::log::Error(std::source_location::current(), "[Config] {}", err);
		return false;
	}
	if (ip.empty() || port == 0)
	{
		err = "config.yml: 端点 " + GetAppName(app_type) + "/" +
		      gb::config::EndpointKindName(kind) + " 的 ip 或端口为空";
		gb::log::Error(std::source_location::current(), "[Config] {}", err);
		return false;
	}
	out = { ip, std::to_string(port) };
	return true;
}
