#include "JZFileSystemWatcher.h"

// 实现说明见头文件注释；仅 Windows 下 ReadDirectoryChangesW 真正生效。
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600   // CancelIoEx 等需要 Vista+
#endif

#include <windows.h>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <cctype>
#include <atomic>
#include "JZDir.h"
#include "JZFileInfo.h"
#include "JZStd.h"

JZ_OBJECT_IMPL(JZFileSystemWatcher, JZObject)

namespace {

// 只统一分隔符/补尾 '/', 不改大小写 —— 对外 emit 的路径要保持磁盘上的原始名称
std::string normalizePath(const std::string& p)
{
    std::string s = p;
    for (char& c : s) if (c == '\\') c = '/';
    if (!s.empty() && s.back() != '/') s += '/';
    return s;
}

// 仅用于 Windows 内部查找键(m_watches / WatchItem::files):
// Windows 文件系统大小写不敏感, 小写化才能让 add/remove/contains 命中同一项。
// 与对外发出的路径无关 —— emit 的 full 始终是原始大小写。
std::string toLower(std::string s)
{
    for (char& c : s) c = (char)::tolower((unsigned char)c);
    return s;
}

std::string parentDirOf(const std::string& filePath)
{
    std::string norm = filePath;
    for (char& c : norm) if (c == '\\') c = '/';
    auto pos = norm.find_last_of('/');
    if (pos == std::string::npos) return ".";
    return norm.substr(0, pos);
}

std::string baseNameOf(const std::string& path)
{
    std::string s = path;
    for (char& c : s) if (c == '\\') c = '/';
    auto pos = s.find_last_of('/');
    return (pos == std::string::npos) ? s : s.substr(pos + 1);
}

} // namespace

struct JZFileSystemWatcher::WatchItem
{
    HANDLE hDir = INVALID_HANDLE_VALUE;
    OVERLAPPED ol = {};
    HANDLE hEvent = nullptr;
    std::vector<BYTE> buffer;
    std::string dirPath;            // 规范化监控目录(结尾 '/', 保留原始大小写, 拼 emit 路径用)
    bool watchAll = false;          // true=监视整目录；false=仅 files 集合内的文件
    std::set<std::string> files;    // watchAll=false 时关注的文件名(小写, 仅内部匹配用)
    std::atomic<bool> stop{false};
    std::thread* thread = nullptr;
    JZFileSystemWatcher* owner = nullptr;
};

JZFileSystemWatcher::JZFileSystemWatcher()
    : sigFileChanged(this)
    , sigFileAdded(this)
    , sigFileRemoved(this)
    , sigFileModified(this)
    , sigFileRenamed(this)
{}
JZFileSystemWatcher::~JZFileSystemWatcher() { clear(); }

bool JZFileSystemWatcher::addPath(const std::string& path)
{
    JZFileInfo fi(path);
    if (!fi.exists())
        return false;

    bool isDir = fi.isDir();
    std::string watchDir = isDir ? JZDir(path).absolutePath()
                                 : JZDir(parentDirOf(path)).absolutePath();
    std::string fileName = isDir ? std::string() : fi.fileName();

    std::string dirNorm = normalizePath(watchDir);
    std::string key = toLower(dirNorm);   // 仅内部 key: 大小写不敏感, 不参与 emit

    {
        JZMutexLocker lock(&m_mutex);
        auto it = m_watches.find(key);
        if (it != m_watches.end())
        {
            WatchItem* item = it->second;
            if (isDir) item->watchAll = true;
            else if (!fileName.empty()) item->files.insert(toLower(fileName));
            return true;
        }
    }

    WatchItem* item = new WatchItem;
    item->owner = this;
    item->dirPath = dirNorm;
    if (isDir) item->watchAll = true;
    else if (!fileName.empty()) item->files.insert(toLower(fileName));
    item->buffer.resize(64 * 1024);

    std::wstring wdir = str_to_wstr(watchDir);
    item->hDir = CreateFileW(wdir.c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (item->hDir == INVALID_HANDLE_VALUE) { delete item; return false; }

    item->hEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (!item->hEvent) { CloseHandle(item->hDir); delete item; return false; }
    item->ol.hEvent = item->hEvent;

    {
        JZMutexLocker lock(&m_mutex);
        m_watches[key] = item;
    }
    item->thread = new std::thread(watchLoop, item);
    return true;
}

bool JZFileSystemWatcher::removePath(const std::string& path)
{
    JZFileInfo fi(path);
    bool isDir = fi.isDir();
    std::string watchDir = isDir ? JZDir(path).absolutePath()
                                 : JZDir(parentDirOf(path)).absolutePath();
    std::string fileName = isDir ? std::string() : fi.fileName();

    std::string dirNorm = normalizePath(watchDir);
    std::string key = toLower(dirNorm);

    WatchItem* item = nullptr;
    {
        JZMutexLocker lock(&m_mutex);
        auto it = m_watches.find(key);
        if (it == m_watches.end())
            return false;
        item = it->second;

        if (isDir)
        {
            m_watches.erase(it);
        }
        else
        {
            if (!fileName.empty()) item->files.erase(toLower(fileName));
            if (!item->watchAll && item->files.empty())
                m_watches.erase(it);
            else
                return true;   // 仍被监视，线程继续运行
        }
    }

    // 真正需要停止该目录监视
    item->stop = true;
    if (item->hDir != INVALID_HANDLE_VALUE)
        CancelIoEx(item->hDir, &item->ol);   // 唤醒挂起的 ReadDirectoryChangesW
    if (item->thread) { item->thread->join(); delete item->thread; }
    if (item->hEvent) CloseHandle(item->hEvent);
    if (item->hDir != INVALID_HANDLE_VALUE) CloseHandle(item->hDir);
    delete item;
    return true;
}

void JZFileSystemWatcher::clear()
{
    std::vector<WatchItem*> items;
    {
        JZMutexLocker lock(&m_mutex);
        for (auto& kv : m_watches) items.push_back(kv.second);
        m_watches.clear();
    }
    for (WatchItem* item : items)
    {
        item->stop = true;
        if (item->hDir != INVALID_HANDLE_VALUE)
            CancelIoEx(item->hDir, &item->ol);
        if (item->thread) { item->thread->join(); delete item->thread; }
        if (item->hEvent) CloseHandle(item->hEvent);
        if (item->hDir != INVALID_HANDLE_VALUE) CloseHandle(item->hDir);
        delete item;
    }
}

bool JZFileSystemWatcher::contains(const std::string& path) const
{
    JZFileInfo fi(path);
    bool isDir = fi.isDir();
    std::string watchDir = isDir ? JZDir(path).absolutePath()
                                 : JZDir(parentDirOf(path)).absolutePath();
    std::string key = toLower(normalizePath(watchDir));
    JZMutexLocker lock(&m_mutex);
    auto it = m_watches.find(key);
    if (it == m_watches.end())
        return false;
    if (isDir)
        return it->second->watchAll;
    std::string fileName = fi.fileName();
    return !it->second->watchAll && it->second->files.count(toLower(fileName)) > 0;
}

void JZFileSystemWatcher::processEvents(WatchItem* item, uint32_t bytes)
{
    BYTE* p = item->buffer.data();
    BYTE* end = p + bytes;
    while (p < end)
    {
        FILE_NOTIFY_INFORMATION* fni = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(p);
        std::wstring wname(fni->FileName, fni->FileNameLength / sizeof(WCHAR));
        std::string name = wstr_to_str(wname);
        for (char& c : name) if (c == '\\') c = '/';
        // full 用原始大小写的文件名, 对外 emit 的就是磁盘上的真实名称;
        // base 小写只用于和 item->files(同样小写) 匹配, 不参与 emit。
        std::string full = item->dirPath + name;
        std::string base = toLower(baseNameOf(name));

        bool interested = item->watchAll || item->files.count(base) > 0;
        if (interested)
        {
            switch (fni->Action)
            {
            case FILE_ACTION_ADDED:
                sigFileAdded.emit(full); sigFileChanged.emit(full); break;
            case FILE_ACTION_REMOVED:
                sigFileRemoved.emit(full); sigFileChanged.emit(full); break;
            case FILE_ACTION_MODIFIED:
                sigFileModified.emit(full); sigFileChanged.emit(full); break;
            case FILE_ACTION_RENAMED_OLD_NAME:
                sigFileRemoved.emit(full); sigFileChanged.emit(full); break;
            case FILE_ACTION_RENAMED_NEW_NAME:
                sigFileAdded.emit(full); sigFileRenamed.emit(full); sigFileChanged.emit(full); break;
            default: break;
            }
        }
        if (fni->NextEntryOffset == 0) break;
        p += fni->NextEntryOffset;
    }
}

void JZFileSystemWatcher::watchLoop(WatchItem* item)
{
    const DWORD bufSize = (DWORD)item->buffer.size();
    while (!item->stop)
    {
        DWORD bytes = 0;
        BOOL ok = ReadDirectoryChangesW(item->hDir, item->buffer.data(), bufSize, TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
            FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION,
            &bytes, &item->ol, nullptr);
        if (!ok) break;   // 目录已失效/句柄错误

        DWORD res = WaitForSingleObject(item->hEvent, INFINITE);
        if (item->stop) break;
        if (res != WAIT_OBJECT_0) break;

        if (!GetOverlappedResult(item->hDir, &item->ol, &bytes, FALSE))
        {
            DWORD err = GetLastError();
            if (err == ERROR_OPERATION_ABORTED) break;  // 被 stop 取消(CancelIoEx)
            // ERROR_NOTIFY_ENUM_DIR 等：缓冲溢出可能丢失少量事件，重新发起监视
            ResetEvent(item->hEvent);
            continue;
        }
        if (bytes > 0)
            item->owner->processEvents(item, (uint32_t)bytes);
        ResetEvent(item->hEvent);
    }
}

#elif defined(__linux__)

#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <unistd.h>
#include <poll.h>
#include <cerrno>
#include <cstring>
#include <atomic>
#include <mutex>
#include <map>
#include <thread>
#include <vector>
#include "JZDir.h"
#include "JZFileInfo.h"

JZ_OBJECT_IMPL(JZFileSystemWatcher, JZObject)

namespace {

// inotify 不支持递归，需要手动为子目录逐个加 watch。
constexpr uint32_t kWatchMask =
    IN_CREATE | IN_DELETE | IN_MODIFY | IN_ATTRIB |
    IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF;

std::string normalizePath(const std::string& p)
{
    std::string s = p;
    if (!s.empty() && s.back() != '/') s += '/';
    return s;
}

std::string parentDirOf(const std::string& filePath)
{
    auto pos = filePath.find_last_of('/');
    if (pos == std::string::npos) return ".";
    return filePath.substr(0, pos);
}

void addWatchRecursive(int fd, std::map<int, std::string>& wdToDir,
                       std::mutex& mtx, const std::string& dir)
{
    int wd = inotify_add_watch(fd, dir.c_str(), kWatchMask);
    if (wd >= 0)
    {
        std::lock_guard<std::mutex> lk(mtx);
        wdToDir[wd] = normalizePath(dir);
    }

    DIR* dp = opendir(dir.c_str());
    if (!dp) return;
    while (dirent* e = readdir(dp))
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        std::string sub = dir + "/" + e->d_name;
        struct stat st;
        if (stat(sub.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
            addWatchRecursive(fd, wdToDir, mtx, sub);
    }
    closedir(dp);
}

void removeWatchesUnder(int fd, std::map<int, std::string>& wdToDir,
                        std::mutex& mtx, const std::string& dirPrefix)
{
    std::string prefix = normalizePath(dirPrefix);
    std::lock_guard<std::mutex> lk(mtx);
    for (auto it = wdToDir.begin(); it != wdToDir.end(); )
    {
        if (it->second == prefix || it->second.find(prefix) == 0)
        {
            inotify_rm_watch(fd, it->first);
            it = wdToDir.erase(it);
        }
        else
            ++it;
    }
}

} // namespace

struct JZFileSystemWatcher::WatchItem
{
    int fd = -1;
    std::string dirPath;                // 规范化监控根目录(结尾 '/')
    bool watchAll = false;              // true=监视整目录；false=仅 files 集合内的文件
    std::set<std::string> files;        // watchAll=false 时关注的文件名
    std::atomic<bool> stop{false};
    std::thread* thread = nullptr;
    JZFileSystemWatcher* owner = nullptr;
    std::mutex mapMutex;
    std::map<int, std::string> wdToDir; // wd -> 规范化目录路径
    std::vector<inotify_event> buffer;  // 按 inotify_event 对齐的读缓冲
};

JZFileSystemWatcher::JZFileSystemWatcher()
    : sigFileChanged(this)
    , sigFileAdded(this)
    , sigFileRemoved(this)
    , sigFileModified(this)
    , sigFileRenamed(this)
{}
JZFileSystemWatcher::~JZFileSystemWatcher() { clear(); }

bool JZFileSystemWatcher::addPath(const std::string& path)
{
    JZFileInfo fi(path);
    if (!fi.exists())
        return false;

    bool isDir = fi.isDir();
    std::string watchDir = isDir ? JZDir(path).absolutePath()
                                 : JZDir(parentDirOf(path)).absolutePath();
    std::string fileName = isDir ? std::string() : fi.fileName();
    std::string dirNorm = normalizePath(watchDir);

    {
        JZMutexLocker lock(&m_mutex);
        auto it = m_watches.find(dirNorm);
        if (it != m_watches.end())
        {
            WatchItem* item = it->second;
            if (isDir) item->watchAll = true;
            else if (!fileName.empty()) item->files.insert(fileName);
            return true;
        }
    }

    WatchItem* item = new WatchItem;
    item->owner = this;
    item->dirPath = dirNorm;
    if (isDir) item->watchAll = true;
    else if (!fileName.empty()) item->files.insert(fileName);
    item->buffer.resize(16 * 1024 / sizeof(inotify_event) + 1);

    item->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (item->fd < 0) { delete item; return false; }

    addWatchRecursive(item->fd, item->wdToDir, item->mapMutex, watchDir);

    {
        JZMutexLocker lock(&m_mutex);
        m_watches[dirNorm] = item;
    }
    item->thread = new std::thread(watchLoop, item);
    return true;
}

bool JZFileSystemWatcher::removePath(const std::string& path)
{
    JZFileInfo fi(path);
    bool isDir = fi.isDir();
    std::string watchDir = isDir ? JZDir(path).absolutePath()
                                 : JZDir(parentDirOf(path)).absolutePath();
    std::string fileName = isDir ? std::string() : fi.fileName();

    std::string dirNorm = normalizePath(watchDir);

    WatchItem* item = nullptr;
    {
        JZMutexLocker lock(&m_mutex);
        auto it = m_watches.find(dirNorm);
        if (it == m_watches.end())
            return false;
        item = it->second;

        if (isDir)
        {
            m_watches.erase(it);
        }
        else
        {
            if (!fileName.empty()) item->files.erase(fileName);
            if (!item->watchAll && item->files.empty())
                m_watches.erase(it);
            else
                return true;   // 仍被监视，线程继续运行
        }
    }

    item->stop = true;
    if (item->thread) { item->thread->join(); delete item->thread; }
    if (item->fd >= 0) close(item->fd);
    delete item;
    return true;
}

void JZFileSystemWatcher::clear()
{
    std::vector<WatchItem*> items;
    {
        JZMutexLocker lock(&m_mutex);
        for (auto& kv : m_watches) items.push_back(kv.second);
        m_watches.clear();
    }
    for (WatchItem* item : items)
    {
        item->stop = true;
        if (item->thread) { item->thread->join(); delete item->thread; }
        if (item->fd >= 0) close(item->fd);
        delete item;
    }
}

bool JZFileSystemWatcher::contains(const std::string& path) const
{
    JZFileInfo fi(path);
    bool isDir = fi.isDir();
    std::string watchDir = isDir ? JZDir(path).absolutePath()
                                 : JZDir(parentDirOf(path)).absolutePath();
    std::string key = normalizePath(watchDir);
    JZMutexLocker lock(&m_mutex);
    auto it = m_watches.find(key);
    if (it == m_watches.end())
        return false;
    if (isDir)
        return it->second->watchAll;
    return !it->second->watchAll && it->second->files.count(fi.fileName()) > 0;
}

void JZFileSystemWatcher::processEvents(WatchItem* item, uint32_t bytes)
{
    char* p = reinterpret_cast<char*>(item->buffer.data());
    char* end = p + bytes;
    while (p + sizeof(inotify_event) <= end)
    {
        const inotify_event* ev = reinterpret_cast<const inotify_event*>(p);

        std::string dir;
        {
            std::lock_guard<std::mutex> lk(item->mapMutex);
            auto it = item->wdToDir.find(ev->wd);
            if (it != item->wdToDir.end())
                dir = it->second;
        }

        if (ev->mask & IN_IGNORED)
        {
            // watch 失效(目录被删/显式移除)：丢弃映射。移走(parent 的 MOVED_FROM)已单独处理，
            // 这里不处理 MOVE_SELF —— IN_MOVE_SELF 先于 parent 的 MOVED_TO 到达，若此时 erase
            // 会误删稍后 addWatchRecursive 可能复用的同一 wd 的新映射。
            std::lock_guard<std::mutex> lk(item->mapMutex);
            item->wdToDir.erase(ev->wd);
        }
        else if (!dir.empty() && ev->len > 0)
        {
            std::string name = ev->name;
            std::string full = dir + name;
            bool isDirEvent = (ev->mask & IN_ISDIR) != 0;

            // 新增/移入子目录：递归加上 watch；移出/删除子目录：移除其下 watch
            if (isDirEvent && (ev->mask & (IN_CREATE | IN_MOVED_TO)))
                addWatchRecursive(item->fd, item->wdToDir, item->mapMutex, full);
            else if (isDirEvent && (ev->mask & (IN_MOVED_FROM | IN_DELETE)))
                removeWatchesUnder(item->fd, item->wdToDir, item->mapMutex, full);

            bool interested = item->watchAll || item->files.count(name) > 0;
            if (interested)
            {
                if (ev->mask & IN_CREATE)  { sigFileAdded.emit(full); sigFileChanged.emit(full); }
                if (ev->mask & IN_DELETE)  { sigFileRemoved.emit(full); sigFileChanged.emit(full); }
                if (ev->mask & IN_MODIFY)  { sigFileModified.emit(full); sigFileChanged.emit(full); }
                if (ev->mask & IN_MOVED_FROM) { sigFileRemoved.emit(full); sigFileChanged.emit(full); }
                if (ev->mask & IN_MOVED_TO) {
                    sigFileAdded.emit(full); sigFileRenamed.emit(full); sigFileChanged.emit(full);
                }
            }
        }

        p += sizeof(inotify_event) + ev->len;
    }
}

void JZFileSystemWatcher::watchLoop(WatchItem* item)
{
    struct pollfd pfd;
    pfd.fd = item->fd;
    pfd.events = POLLIN;

    while (!item->stop)
    {
        int ret = poll(&pfd, 1, 200);
        if (item->stop) break;
        if (ret < 0) { if (errno == EINTR) continue; break; }
        if (ret == 0) continue;   // timeout，回到循环头检查 stop

        ssize_t len = read(item->fd, item->buffer.data(),
                           item->buffer.size() * sizeof(inotify_event));
        if (len > 0)
            item->owner->processEvents(item, (uint32_t)len);
        else if (len < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            break;
    }
}

#endif // _WIN32 || __linux__
