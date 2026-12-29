#pragma once
// ============================================================================
// common/gb_base_prelude.h — S4 过渡头（S9 删除第一方头时一并移除）
//
// MSVC 的模块实现限制：若某翻译单元先 import 了一个在全局模块片段（GMF）里
// 包含标准库/第三方头的模块，之后再 #include 同一个头，就会报 C2572/C2011
// （重复默认参数 / 重复定义）。反过来，只要该头在本翻译单元里已被文本包含过，
// 后续的 #include 被 include guard 挡掉，就不再冲突。
//
// 因此约定：凡包含 import 语句的第一方文件，一律在文件最前面（模块实现单元
// 放在 GMF 里）包含本头。这样 import 之前的文本包含已覆盖 gb_base 各模块 GMF
// 的全部头，import 之后再出现 #include <vector> 之类的语句也是安全的空操作。
//
// 维护规则：gb_base 某模块的 GMF 若新增了标准库/第三方头，需要同步加到这里。
// ============================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <Ws2tcpip.h>
#include <Windows.h>
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif
#else
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#endif

// 标准库（= gb_base 各 .cppm 的 GMF 并集）
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <csignal>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <format>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <math.h>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <queue>
#include <set>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// 第三方（= gb_base 各 .cppm 的 GMF 并集）
#include <spdlog/spdlog.h>
#include <sol/sol.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
