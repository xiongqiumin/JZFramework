#ifndef JZ_PLAT_FORM_H_
#define JZ_PLAT_FORM_H_
#include <string>
#include <vector>
#include <cstddef>
#include "JZGlobal.h"

struct JZFRAMEWORK_API JZFileStat
{
    bool exists = false;
    bool isFile = false;
    bool isDir  = false;
    int size = 0;
    int64_t lastModified = 0;  // 毫秒时间戳
};

class JZFRAMEWORK_API JZPlatformWrapper
{
public:
	virtual ~JZPlatformWrapper();

	virtual int64_t getTickCountNs() = 0;

	// === 内存分配 ===
	// 默认走标准 malloc/free; 具体平台可重写(如 esp32 从 PSRAM 分配)
	virtual void* malloc(size_t size);
	virtual void  free(void *ptr);

	// === 文件句柄操作 ===
	virtual void* fopen(const char *filepath, const char *mode) = 0;
	virtual int fclose(void *fp) = 0;
	virtual size_t fread(void *buf, size_t size, void *fp) = 0;
	virtual size_t fwrite(const void *buf, size_t size, void *fp) = 0;
	// 刷盘: 句柄就是 FILE* 的平台不用重写(默认实现走标准 fflush)
	virtual int fflush(void *fp);
	virtual int fseek(void *fp, int32_t pos, int origin) = 0;
	virtual int32_t ftell(void *fp) = 0;
	virtual int feof(void *fp) = 0;

	// === 文件系统操作 ===
	virtual JZFileStat fileStat(const std::string &filepath) = 0;
	virtual bool fileRemove(const std::string &filepath) = 0;
	virtual bool isAbsolutePath(const std::string &path) = 0;
	virtual std::string currentPath() = 0;
	virtual bool dirCreate(const std::string &path) = 0;
	virtual bool dirRemove(const std::string &path) = 0;
	virtual std::vector<std::string> dirEntryList(const std::string &path) = 0;

	// === 环境变量 ===
	// 桌面/Android 走 OS 的实现; 裸机默认没有这个概念 —— 返回空串/false。
	// 真要在板上支持(如存 NVS), 由具体平台驱动重写这两个虚函数即可。
	virtual std::string getEnv(const std::string &name);
	virtual bool setEnv(const std::string &name, const std::string &value);
};

class JZFRAMEWORK_API JZPlatform
{
public:
	static void setInstance(JZPlatformWrapper *inst);
    static JZPlatformWrapper *instance();

    static int64_t getTickCountMs();
	static int64_t getTickCountNs();

	// 内存分配: 有平台实例时走实例(如 esp32 PSRAM), 否则退化到标准 malloc/free
	static void* malloc(size_t size);
	static void  free(void *ptr);

	// 环境变量(有平台实例时优先问实例):
	//   getEnv: 不存在/平台不支持 -> 空串
	//   setEnv: value 为空 = 删除该变量(对齐 Win32 语义, POSIX 侧也用 unsetenv); 返回是否成功
	// ⚠ OS 的 getenv/setenv 本身不是线程安全的, 只在启动阶段读写; 运行中要频繁改请自己加锁。
	static std::string getEnv(const std::string &name);
	static bool setEnv(const std::string &name, const std::string &value);

	// 关掉 CRT / 系统的**模态错误框**(Windows): 断言、运行时错误、致命崩溃只写 stderr,
	// 进程直接退出 —— 否则自动化(ctest / 脚本 / 后台服务进程)会被弹窗卡死,
	// 而且没人点的时候连报告都看不到。
	// 由 JZApplication 构造时自动调一次, 业务代码不用自己调; 其它平台是空操作。
	// 本地调试想恢复 Abort/Retry/Ignore 弹窗: 设环境变量 JZ_ASSERT_MODE=window(dialog)。
	static void disableErrorDialogs();

	static std::string platform();
	static std::string applicationFilePath();
	static std::string applicationDirPath();
	// 应用私有数据目录 (Android: /storage/emulated/0/Android/data/<包名>/files;
	// 其它平台目前未实现 —— 崩溃报告等只在 Android 分支用它)。
	static std::string applicationDataPath();
	static std::string applicationTmpPath();
};

#endif // !PALT_FORM_H_
