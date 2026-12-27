#include "JZFileOps.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "JZCodeTools.h"   // codeNormalizePath
#include "JZDir.h"
#include "JZFile.h"
#include "JZFileInfo.h"

using namespace std;

namespace JZFileOps
{

bool pathInRoot(const string &root, const string &p)
{
    return !root.empty() && !p.empty() &&
           (p == root ||
            (p.size() > root.size() && p.compare(0, root.size(), root) == 0 && p[root.size()] == '/'));
}

bool validEntryName(const string &name)
{
    return !name.empty() && name != "." && name != ".." &&
           name.find('/') == string::npos && name.find('\\') == string::npos;
}

// 父目录: "C:/a/b" -> "C:/a"; "C:/a" -> "C:/"; "C:/" -> ""
static string parentDirOf(const string &p)
{
    const size_t pos = p.find_last_of('/');
    if (pos == string::npos)
        return string();
    if (pos == 0)
        return "/";
    if (pos == 2 && p.size() >= 3 && p[1] == ':')
        return p.substr(0, 3);
    return p.substr(0, pos);
}

bool list(const string &inputPath, const string &defaultDir, ListResult &out, string &error)
{
    error.clear();
    out = ListResult();

    string path = inputPath;
    if (path.empty())
        path = defaultDir;
    if (path.empty())
        path = JZDir::currentPath();
    path = codeNormalizePath(path);

    JZFileInfo info(path);
    if (!info.exists() || !info.isDir())
    {
        error = "目录不存在: " + path;
        return false;
    }

    out.path = path;
    // 父目录: 到盘符根("C:/")或 "/" 就没了
    const string parent = parentDirOf(path);
    out.parent = (parent == path) ? string() : parent;

    vector<string> names = JZDir(path).entryList(vector<string>(), JZDir::Dirs | JZDir::NoDotAndDotDot);
    std::sort(names.begin(), names.end());
    for (const string &n : names)
    {
        ListEntry d;
        d.name = n;
        d.path = path + "/" + n;
        out.dirs.push_back(d);
    }

    // 文件(文件树的只读浏览): 名字/大小/修改时间。内容不在这里, 走 read。
    vector<string> files = JZDir(path).entryList(vector<string>(), JZDir::Files | JZDir::NoDotAndDotDot);
    std::sort(files.begin(), files.end());
    for (const string &n : files)
    {
        ListEntry f;
        f.name = n;
        f.path = path + "/" + n;
        JZFileInfo fi(f.path);
        f.size = (int64_t)fi.size();
        f.mtime = (int64_t)fi.lastModified();
        out.files.push_back(f);
        if (out.files.size() >= 3000)   // 超大目录截断, 免得一次回几十 MB
            break;
    }

    // 根(盘符)列表: 网页上像 VSCode 的"打开文件夹"那样, 可以从别的盘开始。
    // 不引平台头文件, 直接试 A: .. Z: 是否存在(26 次 stat, 可忽略)。
    for (char ch = 'A'; ch <= 'Z'; ++ch)
    {
        const string d = string(1, ch) + ":/";
        if (JZFileInfo(d).exists() && JZFileInfo(d).isDir())
            out.drives.push_back(d);
    }
    if (out.drives.empty())
        out.drives.push_back("/");

    // 主目录: 界面上放个"快捷入口"
    const char *home = getenv("USERPROFILE");
    if (!home || !*home)
        home = getenv("HOME");
    if (home && *home)
        out.home = codeNormalizePath(home);

    return true;
}

bool readFile(const string &inputPath, int64_t maxBytes, string &data,
              int64_t &size, int64_t &mtime, bool &truncated, string &error,
              int64_t offset)
{
    error.clear();
    data.clear();
    size = 0;
    mtime = 0;
    truncated = false;

    const string path = codeNormalizePath(inputPath);
    JZFileInfo info(path);
    if (path.empty() || !info.exists() || info.isDir())
    {
        error = "文件不存在: " + path;
        return false;
    }

    if (maxBytes <= 0)
        maxBytes = 1024 * 1024;
    if (offset < 0)
        offset = 0;

    JZFile file;
    if (!file.open(path, "rb"))
    {
        error = "打不开(权限?): " + path;
        return false;
    }
    size = (int64_t)info.size();
    mtime = (int64_t)info.lastModified();
    if (offset < size)
    {
        file.seek(offset);
        const int64_t want = std::min(maxBytes, size - offset);
        JZByteArray bytes = file.read(want);
        data.assign(bytes.data(), (size_t)bytes.size());
    }
    file.close();

    truncated = offset + (int64_t)data.size() < size;
    return true;
}

bool writeFile(const string &inputRoot, const string &inputPath, const string &data,
               int64_t offset, string &outPath, int64_t &size, string &error)
{
    error.clear();
    outPath.clear();
    size = 0;

    const string root = codeNormalizePath(inputRoot);
    const string path = codeNormalizePath(inputPath);
    if (root.empty() || path.empty())
    {
        error = "缺少 root / path";
        return false;
    }
    if (!pathInRoot(root, path) || path == root)
    {
        error = "只能写工作区内的文件\n工作区: " + root;
        return false;
    }
    if (offset < 0)
        offset = 0;

    const string parent = parentDirOf(path);
    if (parent.empty() || !JZFileInfo(parent).exists() || !JZFileInfo(parent).isDir())
    {
        error = "目标目录不存在: " + parent;
        return false;
    }

    const JZFileInfo info(path);
    const bool atOffset = offset > 0 && info.exists() && !info.isDir();
    JZFile f;
    if (!f.open(path, atOffset ? "r+b" : "wb"))
    {
        error = "打不开(权限?): " + path;
        return false;
    }
    if (atOffset)
        f.seek(offset);
    const int64_t written = data.empty()
        ? 0
        : f.write(JZByteArray(data.data(), (int)data.size()));
    f.close();
    if (written != (int64_t)data.size())
    {
        error = "写入不完整: " + path;
        return false;
    }

    size = (int64_t)JZFileInfo(path).size();
    outPath = path;
    return true;
}

bool create(const string &inputRoot, const string &inputDir, const string &name,
            bool isDir, string &outPath, string &error)
{
    error.clear();
    outPath.clear();

    const string root = codeNormalizePath(inputRoot);
    const string dir = codeNormalizePath(inputDir);
    if (root.empty() || dir.empty() || name.empty())
    {
        error = "缺少 root / dir / name";
        return false;
    }
    if (!validEntryName(name))
    {
        error = "名字不能带路径分隔符, 也不能是 . 或 ..";
        return false;
    }
    if (!pathInRoot(root, dir))
    {
        error = "只能在工作区内新建\n工作区: " + root + "\n目标: " + dir;
        return false;
    }

    JZFileInfo dirInfo(dir);
    if (!dirInfo.exists() || !dirInfo.isDir())
    {
        error = "目录不存在: " + dir;
        return false;
    }

    const string target = dir + "/" + name;
    if (JZFileInfo(target).exists())
    {
        error = "已存在: " + name;
        return false;
    }

    bool ok = false;
    if (!isDir)
    {
        JZFile f;                       // "wb" 就是"建一个空文件"
        ok = f.open(target, "wb");
        if (ok)
            f.close();
    }
    else
    {
        ok = JZDir(dir).mkpath(target);
    }
    if (!ok)
    {
        error = "创建失败(权限?): " + target;
        return false;
    }

    outPath = target;
    return true;
}

bool renamePath(const string &inputRoot, const string &inputPath, const string &name,
                string &outPath, string &error)
{
    error.clear();
    outPath.clear();

    const string root = codeNormalizePath(inputRoot);
    const string path = codeNormalizePath(inputPath);
    if (root.empty() || path.empty() || name.empty())
    {
        error = "缺少 root / path / name";
        return false;
    }
    if (!pathInRoot(root, path))
    {
        error = "只能改工作区内的东西\n工作区: " + root;
        return false;
    }
    if (path == root)
    {
        error = "不能重命名工作区根目录";
        return false;
    }
    if (!validEntryName(name))
    {
        error = "名字不能带路径分隔符, 也不能是 . 或 ..";
        return false;
    }

    JZFileInfo info(path);
    if (!info.exists())
    {
        error = "不存在: " + path;
        return false;
    }

    const string parent = parentDirOf(path);
    const string target = parent + "/" + name;
    if (target == path)
    {
        outPath = target;
        return true;                    // 名字没变: 当作成功
    }
    if (JZFileInfo(target).exists())
    {
        error = "已存在: " + name;
        return false;
    }

    string err;
    const bool ok = info.isDir() ? JZDir::rename(path, target, &err)
                                 : JZFile::rename(path, target, &err);
    if (!ok)
    {
        error = "重命名失败" + (err.empty() ? string() : (": " + err));
        return false;
    }
    outPath = target;
    return true;
}

// copy/move 共用的目标解析: 源与目标目录都必须在 root 内, 目标名单层, 不允许覆盖。
static bool resolveCopyTarget(const string &inputRoot, const string &inputPath,
                              const string &inputDstDir, const string &name,
                              string &src, string &dst, string &error)
{
    error.clear();
    src.clear();
    dst.clear();

    const string root = codeNormalizePath(inputRoot);
    src = codeNormalizePath(inputPath);
    string dstDir = codeNormalizePath(inputDstDir);
    if (dstDir.empty())
        dstDir = root;                 // 粘贴到工作区根
    const string targetName = name.empty() ? JZFileInfo(src).fileName() : name;

    if (root.empty() || src.empty())
    {
        error = "缺少 root / path";
        return false;
    }
    if (!pathInRoot(root, src))
    {
        error = "只能操作工作区内的东西\n工作区: " + root;
        return false;
    }
    if (src == root)
    {
        error = "不能操作工作区根目录";
        return false;
    }
    if (!pathInRoot(root, dstDir))
    {
        error = "目标目录必须在工作区内\n工作区: " + root;
        return false;
    }
    if (!validEntryName(targetName))
    {
        error = "名字不能带路径分隔符, 也不能是 . 或 ..";
        return false;
    }

    JZFileInfo info(src);
    if (!info.exists())
    {
        error = "不存在: " + src;
        return false;
    }
    JZFileInfo dirInfo(dstDir);
    if (!dirInfo.exists() || !dirInfo.isDir())
    {
        error = "目标目录不存在: " + dstDir;
        return false;
    }

    dst = dstDir + "/" + targetName;
    if (dst == src)
    {
        error.clear();
        return false;                 // 原地粘贴: 调用方当成功, 不重复报错
    }
    if (JZFileInfo(dst).exists())
    {
        error = "目标已存在: " + dst;
        return false;
    }
    return true;
}

bool copyTo(const string &inputRoot, const string &inputPath, const string &dstDir,
            const string &name, string &outPath, string &error)
{
    outPath.clear();
    string src, dst;
    if (!resolveCopyTarget(inputRoot, inputPath, dstDir, name, src, dst, error))
    {
        if (error.empty())
            outPath = src;            // 原地粘贴: 当作成功
        return error.empty();
    }

    JZFileInfo info(src);
    string copyError;
    const bool ok = info.isDir()
        ? JZDir::copyRecursively(src, dst, false, &copyError)
        : JZFile::copy(src, dst, false, &copyError);
    if (!ok)
    {
        error = "复制失败" + (copyError.empty() ? string() : (": " + copyError));
        return false;
    }
    outPath = dst;
    return true;
}

bool moveTo(const string &inputRoot, const string &inputPath, const string &dstDir,
            const string &name, string &outPath, string &error)
{
    outPath.clear();
    string src, dst;
    if (!resolveCopyTarget(inputRoot, inputPath, dstDir, name, src, dst, error))
    {
        if (error.empty())
            outPath = src;            // 原地粘贴: 当作成功
        return error.empty();
    }

    JZFileInfo info(src);
    string moveError;
    const bool ok = info.isDir() ? JZDir::rename(src, dst, &moveError)
                                 : JZFile::rename(src, dst, &moveError);
    if (!ok)
    {
        error = "移动失败" + (moveError.empty() ? string() : (": " + moveError));
        return false;
    }
    outPath = dst;
    return true;
}

bool remove(const string &inputRoot, const string &inputPath, string &error)
{
    error.clear();

    const string root = codeNormalizePath(inputRoot);
    const string path = codeNormalizePath(inputPath);
    if (root.empty() || path.empty())
    {
        error = "缺少 root / path";
        return false;
    }
    if (!pathInRoot(root, path))
    {
        error = "只能删工作区内的东西\n工作区: " + root;
        return false;
    }
    if (path == root)
    {
        error = "不能删除工作区根目录";
        return false;
    }

    JZFileInfo info(path);
    if (!info.exists())
    {
        error = "不存在: " + path;
        return false;
    }

    const bool isDir = info.isDir();
    const bool ok = isDir ? JZDir(path).removeRecursively() : JZFile::remove(path);
    if (!ok)
    {
        error = "删除失败(权限?): " + path;
        return false;
    }
    return true;
}

} // namespace JZFileOps
