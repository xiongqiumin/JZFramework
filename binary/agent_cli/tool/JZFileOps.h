#ifndef JZ_FILE_OPS_H_
#define JZ_FILE_OPS_H_

#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// 文件树 / 目录选择器用的文件操作 —— **一份实现, 两处使用**:
//   ① server 的 /api/fs*(目标 agent 跑在本机: 内置 agent / inproc cli)
//   ② cli 收到控制面转发的 fsReq(目标 agent 在别的机器上, 只能在它本机执行)
//
// 边界模型(与网页上的一致):
//   读 —— 全盘可读(能列、能读任意路径, 只要进程有 OS 权限);
//   写 —— 只允许 root 之内(root 由调用方给, 就是网页上那个"工作区")。
//   ⚠ 这不是安全边界, 只防误操作; 真正的权限由 OS 决定(见 JZVirtualTerminalConfig.h)。
//
// 读文件有 maxBytes 上限: 控制面单个包上限已提到 10MB, 但远端读文件仍按网页可用量截断
// (调用方传 160KB 左右, truncated 告诉前端"只给了一段")。
//
// ⚠ 这里只返回**强类型结构**: 需要 JSON 的只有 HTTP 出口(/api/fs), 由调用方在边界转。
// ---------------------------------------------------------------------------
namespace JZFileOps
{
struct ListEntry
{
    std::string name;
    std::string path;
    int64_t size = 0;    // 目录项不用
    int64_t mtime = 0;   // 目录项不用
};

struct ListResult
{
    std::string path;
    std::string parent;
    std::string home;
    std::vector<ListEntry> dirs;
    std::vector<ListEntry> files;
    std::vector<std::string> drives;
};

// 列目录。path 为空 → 用 defaultDir(再空则进程当前目录)。
// 失败返回 false 并填 error(文案与以前 /api/fs 一致: "目录不存在: ...")。
bool list(const std::string &path, const std::string &defaultDir, ListResult &out,
          std::string &error);

// 读文件原始字节: 从 offset 起最多 maxBytes。二进制安全。
// size = 文件总大小(不是本次读取长度); truncated = 从 offset 起还有没读完的字节。
bool readFile(const std::string &path, int64_t maxBytes, std::string &data,
              int64_t &size, int64_t &mtime, bool &truncated, std::string &error,
              int64_t offset = 0);

// 写文件原始字节: 目标必须在 root 之内; offset=0 覆盖/新建, offset>0 从指定位置写入(分块上传)。
// 二进制安全; outPath = 落地完整路径, size = 写完后文件总大小。
bool writeFile(const std::string &root, const std::string &path, const std::string &data,
               int64_t offset, std::string &outPath, int64_t &size, std::string &error);

// 新建/改名/删除: 目标必须在 root 之内(root 本身也算)。
bool create(const std::string &root, const std::string &dir, const std::string &name,
            bool isDir, std::string &outPath, std::string &error);
bool renamePath(const std::string &root, const std::string &path, const std::string &name,
                std::string &outPath, std::string &error);
bool remove(const std::string &root, const std::string &path, std::string &error);
// 复制/剪切(移动)到目标目录: src 必须在 root 内, dstDir 也必须在 root 内。
// name 为空 = 用源文件名; 目标已存在直接失败(不覆盖)。outPath = 落地后的完整路径。
bool copyTo(const std::string &root, const std::string &path, const std::string &dstDir,
            const std::string &name, std::string &outPath, std::string &error);
bool moveTo(const std::string &root, const std::string &path, const std::string &dstDir,
            const std::string &name, std::string &outPath, std::string &error);

// 名字必须是单层(不含分隔符, 不是 . / ..)
bool validEntryName(const std::string &name);
// p 是否落在 root 之内(root 本身也算)
bool pathInRoot(const std::string &root, const std::string &p);

} // namespace JZFileOps

#endif // !JZ_FILE_OPS_H_
