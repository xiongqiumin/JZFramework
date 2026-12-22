#ifndef JZ_JS_FILE_SCOPE_H_
#define JZ_JS_FILE_SCOPE_H_

#include <string>
#include <vector>

#include "JZGlobal.h"

// ---------------------------------------------------------------------------
// JS 引擎的文件范围(目录边界 + 按区域权限), 口径对齐
// binary/agent_cli/tool/JZVirtualTerminalConfig.h 里的 zone 那部分。
//
// 与那边不同的两点:
//   ① **默认不限制** —— Config 默认 enabled=false, 所有 file/dir 操作照旧放行,
//      只有宿主显式 setFileScope() 打开后才收敛; 想直接要虚拟终端那套标准权限,
//      调 Config::applyStandard() 即可。
//   ② 判定失败由 JZJSCoreModule / fs 抛 JS 异常(EACCES), 不走 DenyReason 那套。
//
// 区域与权限位:
//   工作区      workspaceAccess(默认 All)
//   授信目录    trustedAccess(默认 All; TrustedDir.writable 可单独加写)
//   区域外      outsideAccess(默认 All; 系统临时目录按 allowTempWrite 额外可写)
// 打开限制后各字段才是判定依据, 判定层只看字段, 不读 profile。
// ---------------------------------------------------------------------------
namespace jzjs
{

namespace FileAccess
{
enum Flags
{
    None  = 0,
    Read  = 1,
    Write = 2,
    Exec  = 4,
    All   = Read | Write | Exec,
};
}

enum class Zone
{
    Outside = 0,
    Workspace,
    Trusted,
};

struct TrustedDir
{
    TrustedDir() {}
    TrustedDir(const std::string& p, bool w = false) : path(p), writable(w) {}

    std::string path;
    bool writable = false;
};

struct JZFRAMEWORK_API FileScopeConfig
{
    bool enabled = false;                   // 默认不限制
    std::string workspace;                  // 工作区根
    std::vector<TrustedDir> trustedDirs;    // 授信目录

    int workspaceAccess = FileAccess::All;
    int trustedAccess   = FileAccess::All;
    int outsideAccess   = FileAccess::All;
    bool allowTempWrite = false;            // 系统临时目录额外给写(标准档打开)

    // 展开成虚拟终端的标准档权限: 工作区全开、授信目录只读可执行、区外只读 + 临时目录可写
    void applyStandard();
};

// 路径规范化: 统一分隔符 + 消 "." / ".." + 保留盘符/POSIX 根
JZFRAMEWORK_API std::string normalizePath(const std::string& path);

// 判定一个绝对路径属于哪个区域
JZFRAMEWORK_API Zone zoneOfPath(const FileScopeConfig& cfg, const std::string& absPath);

// 某个绝对路径适用哪些权限(授信目录按 TrustedDir.writable 单独加写)
JZFRAMEWORK_API int accessOfPath(const FileScopeConfig& cfg, const std::string& absPath);

// 统一权限判定: need 是 FileAccess 的位组合, 缺哪一位就报错并返回 false。
// enabled=false 时一律放行。absPath 必须是绝对路径(相对路径由 JZJSEngine 解析后传入)。
JZFRAMEWORK_API bool checkFileAccess(const FileScopeConfig& cfg, const std::string& absPath,
                                     int need, std::string& error);

} // namespace jzjs

#endif // !JZ_JS_FILE_SCOPE_H_
