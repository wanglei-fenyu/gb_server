// ============================================================================
// gb.base.misc : res_path — 资源根目录解析（ResPath 单例）
//   实现单元：res_path.cpp（module gb.base.misc;）
// ============================================================================
module;
#include <string>

export module gb.base.misc : res_path;
import :singleton;
export {
class ResPath : public Singleton<ResPath>
{
public:
    ResPath();
    void SetResRootPath(const std::string& path);
	std::string FindResPath(const std::string& res);
	std::string FindResPath(const char* res);
    std::string GetCurrentExePath();
	std::string GetCurrentExeDirectory();

private:
	std::string _resPath;
};
} // export
