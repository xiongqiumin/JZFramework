#ifndef JZ_GLOBAL_H_
#define JZ_GLOBAL_H_
// ============================================================================
// JZFRAMEWORK_API — 导出宏 (为将来把 JZFramework 编译成动态库 DLL 做准备)
//
// 默认(静态库 / 未定义 JZFRAMEWORK_DYNAMIC): 宏为空, 对现有静态编译零影响。
//
// 启用动态库的方式:
//   1. 把 JZFramework 改为 SHARED 库 (见 JZFramework.cmake 的 JZFRAMEWORK_DYNAMIC 选项);
//   2. 编译本框架时, CMake 会自动定义 JZFramework_EXPORTS -> dllexport;
//   3. 外部使用方只需定义 JZFRAMEWORK_DYNAMIC -> dllimport。
// ============================================================================
#if defined(_WIN32)
    #if defined(JZFRAMEWORK_DYNAMIC)
        #ifdef JZFramework_EXPORTS
            #define JZFRAMEWORK_API __declspec(dllexport)
        #else
            #define JZFRAMEWORK_API __declspec(dllimport)
        #endif
    #else
        #define JZFRAMEWORK_API
    #endif
#else
    #if defined(JZFRAMEWORK_DYNAMIC) && defined(__GNUC__)
        #define JZFRAMEWORK_API __attribute__((visibility("default")))
    #else
        #define JZFRAMEWORK_API
    #endif
#endif

#include <assert.h>
#include <string>
#include <inttypes.h>

#define JZ_OS_WINDOWS   0
#define JZ_OS_LINUX     1
#define JZ_OS_FREE_RTOS 2
#define JZ_OS_RT_THREAD 3
#define JZ_OS_WASM      4

#ifndef JZ_OS
#if defined(_WIN32) || defined(_WIN64)
#define JZ_OS JZ_OS_WINDOWS
#elif defined(__linux__) && !defined(__EMSCRIPTEN__)
#define JZ_OS JZ_OS_LINUX
#elif defined(__EMSCRIPTEN__)
#define JZ_OS JZ_OS_WASM
#else
#include "JZFrameworkConfig.h"
#endif
#endif


#define JZ_ASSERT(condition)          \
    do {                              \
        if (!(condition)) {           \
            jzassert_log(__FILE__, __LINE__, #condition);  \
        }                             \
    } while (0)

#define JZ_ASSERT_X(condition, desc)                      \
    do                                                    \
    {                                                     \
        if (!(condition))                                 \
        {                                                 \
            jzassert_log(__FILE__, __LINE__, desc);       \
        }                                                 \
    } while (0)

#ifndef NDEBUG
#define JZ_DEBUG_ASSERT(expr) JZ_ASSERT(expr)
#else
#define JZ_DEBUG_ASSERT(expr) ((void)0)
#endif

#define JZ_DISABLE_COPY(Class) \
    Class(const Class &) = delete; \
    Class &operator=(const Class &) = delete;

#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX)
#define JZ_OS_NORMAL
#endif

// 有**完整 C++ 线程原语**(std::mutex / std::condition_variable / std::thread)的平台:
// Windows / Linux / WASM。
//   · 与 JZ_OS_NORMAL 分开: 后者还意味着"有常规文件系统/进程/宽字符路径"这类假设;
//   · WASM 要求编译期带 -pthread(见 cmake/wasm.cmake), 否则 libc++ 的线程原语
//     在运行期会 abort("threads not supported"), 现代浏览器(需 SharedArrayBuffer)
//     全都支持。
#if (JZ_OS == JZ_OS_WINDOWS || JZ_OS == JZ_OS_LINUX || JZ_OS == JZ_OS_WASM)
#define JZ_OS_STD_THREAD
#endif

#if defined(__GNUC__) || defined(__clang__)
#define JZ_UNREACHABLE() do { __builtin_trap(); __builtin_unreachable(); } while (0)
#elif defined(_MSC_VER)
#define JZ_UNREACHABLE() do { __debugbreak(); __assume(0); } while (0)
#else
#define JZ_UNREACHABLE() do { (void)0; abort(); } while (0)
#endif

#define JZ_FUNC_INFO __FUNCTION__

#define jz_signals public

namespace JZ
{    
enum EndFlag
{
    endl,
};

enum ConnectType
{
    AutoConnection,
    DirectConnection,
    QueuedConnection,
    BlockingQueuedConnection,
};

enum OpenMode {
    ReadOnly,
    WriteOnly,
    ReadWrite,
};

enum SplitBehavior
{
    KeepEmptyParts,  // 保留空字符串项
    SkipEmptyParts   // 跳过空字符串项
};
}

// ⚠ 自由函数同样要显式导出(见 JZDebug.h 的说明): JZ_ASSERT 展开就会调 jzassert_log,
//   任何 exe 只要用到 JZ_ASSERT 就依赖它的导出。
JZFRAMEWORK_API void jzassert_log(const char *file, int line, const char *message);
JZFRAMEWORK_API const char *jzVersion();
// 构建信息(单行): "branch:master, commit:f20caae, built:2026-12-09 03:00:00 UTC, platform:Linux x86_64"
// 与 jzVersion() 的区别: 不带模块清单, 带构建时间与目标平台 —— 各 exe 的 -v/--version 用它。
JZFRAMEWORK_API const char *jzBuildInfo();

#endif