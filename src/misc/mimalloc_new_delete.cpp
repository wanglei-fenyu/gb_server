// 全局接管 C++ new/delete 到 mimalloc（仅 Windows 需要，仅唯一编译单元包含）。
//
// Linux: mimalloc/*:override=True 的静态库（alloc-override.c）已定义
//        malloc/free/realloc 以及全部 operator new/delete，链接器层面
//        直接覆盖 glibc，无需也不能再重复定义 operator new/delete。
// Windows: 静态库不覆盖 CRT malloc，故采用 shared + win_redirect。本文件
//          引入官方头文件全局重载 operator new/delete，其中的 mi_* 调用
//          同时确保 exe 导入 mimalloc*.dll；mimalloc*.dll 导入的
//          mimalloc-redirect.dll 会在加载时重定向 CRT malloc/free/realloc，
//          因此业务源码无需任何显式 mi_* 调用。
//
// mimalloc-new-delete.h 明确要求只能在唯一一个编译单元包含；本项目所有目标
// 都 glob 收集 src/ 下全部 .cpp，因此本文件自动进入每个可执行文件与测试程序。
#ifdef _WIN32
#include <mimalloc-new-delete.h>
#endif
