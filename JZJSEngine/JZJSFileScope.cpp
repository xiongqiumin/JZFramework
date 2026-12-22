// 见 JZJSFileScope.h: JS 引擎的文件范围判定(目录边界 + 按区域权限)
#define _CRT_SECURE_NO_WARNINGS
#include "JZJSFileScope.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <vector>

namespace jzjs
{

namespace
{

const char* zoneText(Zone z)
{
    switch (z)
    {
    case Zone::Workspace: return "工作区";
    case Zone::Trusted:   return "授信目录";
    default:              return "区域外";
    }
}

std::string toLower(const std::string& s)
{
    std::string r = s;
    for (char& c : r)
        c = (char)std::tolower((unsigned char)c);
    return r;
}

std::string normalizeRoot(const std::string& path)
{
    std::string r = normalizePath(path);
    while (r.size() > 1 && r.back() == '/')
    {
        // "C:/" 这种盘符根保留尾斜杠, 削成 "C:" 会变成"该盘当前目录"
        if (r.size() == 3 && r[1] == ':')
            break;
        r.pop_back();
    }
    return r;
}

// root 为空 = 未配置边界, 匹配任何路径(仅在调用方已保证 root 非空时用)
bool isSubPath(const std::string& path, const std::string& root)
{
    std::string a = toLower(normalizePath(path));
    std::string b = toLower(normalizeRoot(root));
    if (a == b)
        return true;
    if (b.empty())
        return true;
    if (!b.empty() && b.back() == '/')   // "/" 或 "C:/" 根
        return a.size() > b.size() && a.compare(0, b.size(), b) == 0;
    return a.size() > b.size() && a.compare(0, b.size(), b) == 0 && a[b.size()] == '/';
}

const std::vector<std::string>& tempDirs()
{
    static const std::vector<std::string> dirs = []() -> std::vector<std::string>
    {
        std::vector<std::string> out;
        auto add = [&out](const char* p)
        {
            if (!p || !*p)
                return;
            std::string t = normalizeRoot(p);
            if (t.empty())
                return;
            for (const auto& x : out)
                if (x == t)
                    return;
            out.push_back(t);
        };
#ifdef _WIN32
        add(std::getenv("TEMP"));
        add(std::getenv("TMP"));
        add(std::getenv("TMPDIR"));
        add("C:/Windows/Temp");
#else
        add(std::getenv("TMPDIR"));
        add("/tmp");
#endif
        return out;
    }();
    return dirs;
}

bool isTempPath(const std::string& absPath)
{
    for (const auto& t : tempDirs())
    {
        if (isSubPath(absPath, t))
            return true;
    }
    return false;
}

int accessOfZone(const FileScopeConfig& cfg, Zone z, const std::string& absPath)
{
    std::string p = normalizePath(absPath);

    if (z == Zone::Workspace)
        return cfg.workspaceAccess;

    if (z == Zone::Trusted)
    {
        int access = cfg.trustedAccess;
        for (const auto& d : cfg.trustedDirs)
        {
            if (d.writable && isSubPath(p, d.path))
            {
                access |= FileAccess::Write;
                break;
            }
        }
        return access;
    }

    int access = cfg.outsideAccess;
    if (cfg.allowTempWrite && isTempPath(p))
        access |= FileAccess::Write;
    return access;
}

} // namespace

void FileScopeConfig::applyStandard()
{
    enabled = true;
    workspaceAccess = FileAccess::All;
    trustedAccess   = FileAccess::Read | FileAccess::Exec;
    outsideAccess   = FileAccess::Read;
    allowTempWrite  = true;
}

std::string normalizePath(const std::string& path)
{
    std::string p = path;
    for (char& c : p)
        if (c == '\\')
            c = '/';

    std::string prefix;
    if (p.size() >= 2 && p[1] == ':')
    {
        prefix = p.substr(0, 2);
        p = p.substr(2);
    }
    else if (!p.empty() && p[0] == '/')
    {
        prefix = "/";
        p = p.substr(1);
    }

    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < p.size())
    {
        size_t slash = p.find('/', pos);
        std::string seg = (slash == std::string::npos) ? p.substr(pos)
                                                       : p.substr(pos, slash - pos);
        if (seg == "..")
        {
            if (!out.empty())
                out.pop_back();
        }
        else if (!seg.empty() && seg != ".")
        {
            out.push_back(seg);
        }
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }

    std::string joined;
    for (size_t i = 0; i < out.size(); i++)
    {
        if (i)
            joined += "/";
        joined += out[i];
    }
    if (prefix.empty())
        return joined;
    if (prefix == "/")
        return "/" + joined;
    return prefix + "/" + joined;
}

Zone zoneOfPath(const FileScopeConfig& cfg, const std::string& absPath)
{
    std::string root = normalizeRoot(cfg.workspace);
    if (!root.empty() && isSubPath(absPath, root))
        return Zone::Workspace;

    for (const auto& d : cfg.trustedDirs)
    {
        std::string t = normalizeRoot(d.path);
        if (!t.empty() && isSubPath(absPath, t))
            return Zone::Trusted;
    }
    return Zone::Outside;
}

int accessOfPath(const FileScopeConfig& cfg, const std::string& absPath)
{
    return accessOfZone(cfg, zoneOfPath(cfg, absPath), absPath);
}

bool checkFileAccess(const FileScopeConfig& cfg, const std::string& absPath,
                     int need, std::string& error)
{
    error.clear();
    if (!cfg.enabled || need == FileAccess::None)
        return true;

    std::string p = normalizePath(absPath);
    Zone z = zoneOfPath(cfg, p);
    int access = accessOfZone(cfg, z, p);
    std::string where = zoneText(z);

    if ((need & FileAccess::Read) && !(access & FileAccess::Read))
    {
        error = "EACCES: 当前策略不允许读" + where + ": " + absPath;
        return false;
    }
    if ((need & FileAccess::Write) && !(access & FileAccess::Write))
    {
        error = "EACCES: 当前策略不允许写" + where +
                "(写只允许工作区、系统临时目录, 或被标记为可写的授信目录): " + absPath;
        return false;
    }
    if ((need & FileAccess::Exec) && !(access & FileAccess::Exec))
    {
        error = "EACCES: 当前策略不允许执行" + where + "的程序: " + absPath;
        return false;
    }
    return true;
}

} // namespace jzjs
