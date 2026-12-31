// JZNetFileTrans mesh 文件传输自包含测试 (loopback, 贴合真实拓扑):
//   server 群空间(JZNetServer, -1) <-TCP- cli(JZNetClient x3, 1000)
//                                     -TCP-> nodeA(JZNetServer, 1001)
//                                     -TCP-> nodeB(JZNetServer, 1002)
//   cli 侧三条连接的 FileTrans 共享一个 RouteStore(同一逻辑端点); server/nodeA/nodeB 各自服务端角色。
//   覆盖: hello 广播路由收敛、cli<->server 空间、cli<->node、nodeA<->nodeB 端到端 mesh 转发、
//         push/pull file/dir/dir_sync、check_md5、list_dir、mkdir/rmfile/rmdir。
//   每步 sigTaskFinished 异步驱动, 带总超时看门狗; 不阻塞事件循环。

#include <functional>
#include <memory>
#include <string>

#include "JZApplication.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZFileInfo.h"
#include "JZStd.h"        // str_startsWith
#include "JZTimer.h"

#include "JZNetPacket.h"
#include "JZNetClient.h"
#include "JZNetServer.h"
#include "JZNetFileTrans.h"

#include "net_test_common.h"

using namespace std;

#define LOG(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

namespace {

const int64_t kCliId = 1000;
const int64_t kNodeAId = 1001;
const int64_t kNodeBId = 1002;
const int kWatchdogMs = 20000;
const string kContent = "hello mesh file transfer 0123456789\n";
// 跨轮传输用例: 必须明显大于 JZNetFileTrans 的单轮包上限(128KB), 才会走到"分多次
// fileDataReq/Res 搬一个文件"的路径; kBigExactSize 则故意凑成 128KB 的整数倍,
// 压"判尾只看够不够到文件尾"这条边界(整倍数时旧的 == 比较会误判失败)。
const int kBigSize = 300 * 1024;
const int kBigExactSize = 256 * 1024;      // 正好 2 * 单轮包上限(m_eachRoundSize)

string makeRepeat(const string &unit, int totalBytes)
{
    string s;
    s.reserve((size_t)totalBytes + unit.size());
    while ((int)s.size() < totalBytes)
        s += unit;
    s.resize((size_t)totalBytes);
    return s;
}

void check(bool cond, const string &where, const string &detail)
{
    if (!cond)
        netReportError("FileTrans/" + where, detail);
}

bool writeFile(const string &path, const string &content)
{
    JZFile f;
    if (!f.open(path, "wb")) return false;
    f.write(content.data(), (int64_t)content.size());
    f.close();
    return true;
}

bool readFile(const string &path, string &out)
{
    JZFile f;
    if (!f.open(path, "rb")) return false;
    JZByteArray buf = f.readAll();
    out.assign(buf.constData(), (size_t)buf.size());
    f.close();
    return true;
}

// 服务端角色(rootDir + pathPolicy)的接线助手
// enforceAccess=true 时策略**真的**按 access 位把关(读=沙箱内任意路径, 写=沙箱内,
// 删=额外要求 PathDelete 被显式允许)。这样 RmFile/RmDir 的"删除权限"才有用例覆盖 ——
// 忽略 access 的策略永远只走 fullPath 一条路, 权限分支等于没测。
void setupServerRole(JZNetServer *&server, JZNetFileTrans *ft, int64_t id,
                     const string &dir, int port, JZObject *owner, bool enforceAccess = false,
                     bool *expectDisconnect = nullptr)
{
    server = new JZNetServer(owner);
    check(server->listen("127.0.0.1", port), "SETUP", "监听失败 port=" + to_string(port));
    ft->setId(id, server);
    ft->setRootDir(dir);
    ft->setPathPolicy([ft, enforceAccess](const string &path, int access, string &resolved, string &err) {
        resolved = ft->fullPath(path);
        if (resolved.empty()) { err = "路径越界: " + path; return false; }
        if (enforceAccess && access & JZNetFileTrans::PathDelete)
        {
            // 删除要单独批: 只放行沙箱里那个专门的 "deletable" 子目录, 其余一律拒
            const string marker = ft->rootDir() + "/deletable/";
            if (!str_startsWith(resolved, marker))
            {
                err = "禁止删除: " + path;
                return false;
            }
        }
        return true;
    });
    connect(&server->sigPacketReceive, owner,
            [ft](uint64_t conn, JZNetPackPtr p) { ft->recvPack(conn, p); });
    connect(&server->sigDisconnected, owner, [expectDisconnect](uint64_t) {
        if (expectDisconnect && *expectDisconnect)
            return;   // 用例 19 主动断链, 服务端侧断开也在预期内
        netReportError("FileTrans", "服务端连接异常断开");
    });
}

class FileTransMeshTest : public JZObject
{
public:
    FileTransMeshTest(JZEventLoop *loop)
        : JZObject(nullptr), m_loop(loop)
        , m_ftSpace(this), m_ftNodeA(this), m_ftNodeB(this)
        , m_ftCliToSpace(this), m_ftCliToA(this), m_ftCliToB(this)
    {
        JZNetPackInit();   // 幂等, 注册 FileTrans 那一族包

        // 落 exe 边(applicationDirPath), 不落当前工作目录 —— 从仓库根跑测试也不脏源码树
        m_base = jzApp->applicationDirPath() + "/.jz_filetrans_test";
        JZDir(m_base).removeRecursively();
        m_spaceDir = m_base + "/space";
        m_aDir = m_base + "/nodeA";
        m_bDir = m_base + "/nodeB";
        m_cliDir = m_base + "/cli";
        check(JZDir(m_spaceDir).mkpath(m_spaceDir) && JZDir(m_aDir).mkpath(m_aDir) &&
              JZDir(m_bDir).mkpath(m_bDir) && JZDir(m_cliDir).mkpath(m_cliDir),
              "SETUP", "建临时目录失败");

        setupServerRole(m_spaceSrv, &m_ftSpace, JZNetFileTrans::kSpaceEndpointId, m_spaceDir,
                        18261, this, false, &m_expectDisconnect);
        setupServerRole(m_nodeASrv, &m_ftNodeA, kNodeAId, m_aDir, 18262, this);
        setupServerRole(m_nodeBSrv, &m_ftNodeB, kNodeBId, m_bDir, 18263, this, true);   // nodeB 真的按 access 把关

        // cli 侧三条 client 连接共享同一个 RouteStore(一个逻辑端点)
        m_cliStore.reset(new JZNetFileTrans::RouteStore());
        m_ftCliToSpace.setRouteStore(m_cliStore);
        m_ftCliToA.setRouteStore(m_cliStore);
        m_ftCliToB.setRouteStore(m_cliStore);
        setupCli(m_cliToSpace, m_ftCliToSpace, "127.0.0.1", 18261);
        setupCli(m_cliToA, m_ftCliToA, "127.0.0.1", 18262);
        setupCli(m_cliToB, m_ftCliToB, "127.0.0.1", 18263);
        m_ftCliToSpace.addRoute(JZNetFileTrans::kSpaceEndpointId, m_cliToSpace, 0);

        // 所有实例的完成信号都进分发, 但只认 (发起实例, taskId) 匹配的那个;
        // 响应端完成任务也会发 sigTaskFinished, 不能误当成本步发起任务的回执。
        for (JZNetFileTrans *ft : { &m_ftSpace, &m_ftNodeA, &m_ftNodeB,
                                    &m_ftCliToSpace, &m_ftCliToA, &m_ftCliToB })
            connect(&ft->sigTaskFinished, this, [this, ft](const JZNetFileTaskResult &r) {
                if (ft == m_waitFt && r.taskId == m_waitTask)
                    onFinish(r);
            });

        m_watchdog = new JZTimer(this);
        connect(&m_watchdog->sigTimeout, this, [this]() {
            netReportError("FileTrans", "总超时: 停在第 " + to_string(m_step) + " 步");
        });
        m_watchdog->setSingleShot(true);   // 只报一次, 别每 20s 重复刷
        m_watchdog->start(kWatchdogMs);

        m_cliToSpace->connectToHost("127.0.0.1", 18261);
        m_cliToA->connectToHost("127.0.0.1", 18262);
        m_cliToB->connectToHost("127.0.0.1", 18263);
    }

    ~FileTransMeshTest() override
    {
        JZDir(m_base).removeRecursively();
    }

private:
    void setupCli(JZNetClient *&client, JZNetFileTrans &ft, const string &host, int port)
    {
        (void)host; (void)port;
        client = new JZNetClient(this);
        // 真实时序: cli 从 server 的 helloAck 拿到 endpointId 后才建 node 连接,
        // 因此三条连接建连时 cli 的全局 id 已确定, 首次 Hello 即带上 srcId=kCliId。
        ft.setId(kCliId, client);
        connect(&client->sigPacketReceive, this,
                [&ft](JZNetPackPtr p) { ft.recvPack(0, p); });
        connect(&client->sigConnected, this, [this]() {
            if (++m_connected < 3)
                return;
            JZTimer::singleShot(150, this, [this]() { runStep(0); });
        });
        connect(&client->sigDisconnected, this, [this, &ft]() {
            // 贴合真实链路(JZNodeLink/JZHubLink::onDisconnected): 断链即在途任务判失败
            ft.closeConn(0);
            // 用例 19 会主动 disconnectFromHost 来测"断链收口", 那是预期内的断开
            if (m_expectDisconnect)
            {
                LOG("[FileTrans] (预期内的主动断链)");
                return;
            }
            netReportError("FileTrans", "cli 连接异常断开");
        });
    }

    void onFinish(const JZNetFileTaskResult &r) { m_onDone(r); }

    void expect(const string &name, JZNetFileTrans *ft, JZNetFileTaskPtr task,
                const function<void(const JZNetFileTaskResult &)> &verify, int nextStep)
    {
        expectOk(name, ft, task, verify, nextStep, true);
    }

    // expectOk: okExpected=false 时断言任务**失败**(错误路径用例), 并把原因交给 verify 细查。
    void expectOk(const string &name, JZNetFileTrans *ft, JZNetFileTaskPtr task,
                  const function<void(const JZNetFileTaskResult &)> &verify, int nextStep,
                  bool okExpected)
    {
        check((bool)task, name, "启动任务返回空");
        m_waitFt = ft;
        m_waitTask = task->taskId;
        m_onDone = [this, name, verify, nextStep, okExpected](const JZNetFileTaskResult &r)
        {
            m_waitFt = nullptr;
            check(r.ok == okExpected, name,
                  string(okExpected ? "任务失败: " : "本应失败却成功了: ") + r.error);
            verify(r);
            LOG("[FileTrans] OK %s", name.c_str());
            runStep(nextStep);
        };
    }

    void runStep(int s)
    {
        m_step = s;
        const string cliLocal = m_cliDir + "/src.txt";
        switch (s)
        {
        case 0:
            // cli -> server 空间: push_file
            check(writeFile(cliLocal, kContent), "push", "写 cli 本地文件失败");
            expect("cli->space push_file", &m_ftCliToSpace,
                   m_ftCliToSpace.pushFile(JZNetFileTrans::kSpaceEndpointId, cliLocal, "in_space.txt"),
                   [this](const JZNetFileTaskResult &) {
                       string got;
                       check(readFile(m_spaceDir + "/in_space.txt", got) && got == kContent,
                             "push", "space 收到文件内容不符");
                   }, 1);
            break;
        case 1:
            expect("cli<-space pull_file", &m_ftCliToSpace,
                   m_ftCliToSpace.pullFile(JZNetFileTrans::kSpaceEndpointId, "in_space.txt",
                                           m_cliDir + "/from_space.txt"),
                   [this](const JZNetFileTaskResult &) {
                       string got;
                       check(readFile(m_cliDir + "/from_space.txt", got) && got == kContent,
                             "pull", "cli 拉回文件内容不符");
                   }, 2);
            break;
        case 2:
            expect("cli/space check_md5", &m_ftCliToSpace,
                   m_ftCliToSpace.checkMd5(JZNetFileTrans::kSpaceEndpointId, cliLocal, "in_space.txt"),
                   [](const JZNetFileTaskResult &) {}, 3);
            break;
        case 3:
            expect("space list_dir", &m_ftCliToSpace,
                   m_ftCliToSpace.listDir(JZNetFileTrans::kSpaceEndpointId, "."),
                   [](const JZNetFileTaskResult &r) {
                       bool found = false;
                       for (const string &f : r.fileList) if (f == "in_space.txt") found = true;
                       check(found, "list_dir", "space 目录未见 in_space.txt");
                   }, 4);
            break;
        case 4:
            // cli -> nodeA: push_file
            expect("cli->nodeA push_file", &m_ftCliToA,
                   m_ftCliToA.pushFile(kNodeAId, cliLocal, "from_cli.txt"),
                   [this](const JZNetFileTaskResult &) {
                       string got;
                       check(readFile(m_aDir + "/from_cli.txt", got) && got == kContent,
                             "cli->nodeA", "nodeA 收到文件内容不符");
                   }, 5);
            break;
        case 5:
            // MESH: nodeA -> nodeB (两端都在 node, 经 cli 中转, 无落盘到 cli)
            expect("nodeA->nodeB push_file (mesh)", &m_ftNodeA,
                   m_ftNodeA.pushFile(kNodeBId, "from_cli.txt", "from_nodeA.txt"),
                   [this](const JZNetFileTaskResult &) {
                       string got;
                       check(readFile(m_bDir + "/from_nodeA.txt", got) && got == kContent,
                             "mesh A->B", "nodeB 收到文件内容不符");
                   }, 6);
            break;
        case 6:
            // MESH 反向: nodeB -> nodeA
            expect("nodeB->nodeA push_file (mesh)", &m_ftNodeB,
                   m_ftNodeB.pushFile(kNodeAId, "from_nodeA.txt", "from_nodeB.txt"),
                   [this](const JZNetFileTaskResult &) {
                       string got;
                       check(readFile(m_aDir + "/from_nodeB.txt", got) && got == kContent,
                             "mesh B->A", "nodeA 收到文件内容不符");
                   }, 7);
            break;
        case 7:
            // MESH: 跨 node check_md5
            expect("nodeA/nodeB check_md5 (mesh)", &m_ftNodeA,
                   m_ftNodeA.checkMd5(kNodeBId, "from_cli.txt", "from_nodeA.txt"),
                   [](const JZNetFileTaskResult &) {}, 8);
            break;
        case 8:
        {
            // MESH: nodeA -> nodeB push_dir_sync (含子目录与多文件)
            check(JZDir(m_aDir + "/tree/sub").mkpath(m_aDir + "/tree/sub"), "setup", "建 tree 失败");
            check(writeFile(m_aDir + "/tree/a.txt", "aaa"), "setup", "写 tree/a.txt 失败");
            check(writeFile(m_aDir + "/tree/sub/b.txt", "bbb"), "setup", "写 tree/sub/b.txt 失败");
            expect("nodeA->nodeB push_dir_sync (mesh)", &m_ftNodeA,
                   m_ftNodeA.pushDirSync(kNodeBId, m_aDir + "/tree", "rtree"),
                   [this](const JZNetFileTaskResult &) {
                       string a, b;
                       check(readFile(m_bDir + "/rtree/a.txt", a) && a == "aaa", "dir_sync", "rtree/a.txt 不符");
                       check(readFile(m_bDir + "/rtree/sub/b.txt", b) && b == "bbb", "dir_sync", "rtree/sub/b.txt 不符");
                   }, 9);
            break;
        }
        case 9:
            // MESH: cli <- nodeB pull_dir (本地目标目录须已存在, 与真实工具一致)
            check(JZDir(m_cliDir + "/ltree").mkpath(m_cliDir + "/ltree"), "setup", "建 ltree 失败");
            expect("cli<-nodeB pull_dir (mesh)", &m_ftCliToB,
                   m_ftCliToB.pullDir(kNodeBId, "rtree", m_cliDir + "/ltree"),
                   [this](const JZNetFileTaskResult &) {
                       string a, b;
                       check(readFile(m_cliDir + "/ltree/a.txt", a) && a == "aaa", "pull_dir", "ltree/a.txt 不符");
                       check(readFile(m_cliDir + "/ltree/sub/b.txt", b) && b == "bbb", "pull_dir", "ltree/sub/b.txt 不符");
                   }, 10);
            break;
        case 10:
            expect("space rmfile", &m_ftCliToSpace,
                   m_ftCliToSpace.rmfile(JZNetFileTrans::kSpaceEndpointId, "in_space.txt"),
                   [this](const JZNetFileTaskResult &) {
                       check(!JZFile::exists(m_spaceDir + "/in_space.txt"), "rmfile", "in_space.txt 未删");
                   }, 11);
            break;
        case 11:
            expect("space mkdir", &m_ftCliToSpace,
                   m_ftCliToSpace.mkdir(JZNetFileTrans::kSpaceEndpointId, "box"),
                   [this](const JZNetFileTaskResult &) {
                       check(JZDir(m_spaceDir + "/box").exists(), "mkdir", "space/box 未创建");
                   }, 12);
            break;
        case 12:
            expect("space rmdir", &m_ftCliToSpace,
                   m_ftCliToSpace.rmdir(JZNetFileTrans::kSpaceEndpointId, "box"),
                   [this](const JZNetFileTaskResult &) {
                       check(!JZDir(m_spaceDir + "/box").exists(), "rmdir", "space/box 未删");
                   }, 13);
            break;
        case 13:
        {
            // 跨轮传输: 大文件(> 单轮包上限 128KB)必须被拆成多次 fileDataReq/Res 搬完。
            // 300KB 故意不是 128KB 的整数倍 —— 最后一块是短读, 判尾只能看 offset 到没到文件尾。
            const string big = makeRepeat("0123456789abcdef", kBigSize);
            check(writeFile(m_aDir + "/big.txt", big), "setup", "写 big.txt 失败");
            expect("cli<-nodeA pull_file (multi-round)", &m_ftCliToA,
                    m_ftCliToA.pullFile(kNodeAId, "big.txt", m_cliDir + "/big.txt"),
                    [this, big](const JZNetFileTaskResult &) {
                        string got;
                        check(readFile(m_cliDir + "/big.txt", got)
                                  && got.size() == (size_t)kBigSize,
                              "multi-round", "大文件长度不符: " + to_string(got.size()));
                        check(got == big, "multi-round", "大文件内容不符");
                    }, 14);
            break;
        }
        case 14:
        {
            // 边界: 文件大小正好等于单轮包上限的整数倍(2 * 128KB)。
            // 判尾若写成"读出的块 != 一整轮 即结束", 这里会被误判失败。
            const string exact = makeRepeat("xy", kBigExactSize);
            check(writeFile(m_aDir + "/exact.txt", exact), "setup", "写 exact.txt 失败");
            expect("cli<-nodeA pull_file (exact multiple of round)", &m_ftCliToA,
                    m_ftCliToA.pullFile(kNodeAId, "exact.txt", m_cliDir + "/exact.txt"),
                    [this, exact](const JZNetFileTaskResult &) {
                        string got;
                        check(readFile(m_cliDir + "/exact.txt", got)
                                  && got.size() == (size_t)kBigExactSize,
                              "exact", "整数倍文件长度不符: " + to_string(got.size()));
                        check(got == exact, "exact", "整数倍文件内容不符");
                    }, 15);
            break;
        }
        case 15:
        {
            // 绝对路径的处理(fullPath 的**故意设计**, 容易被误会成 bug, 这里把它钉住):
            //   · 已落在 root 内的绝对路径 -> 原样返回;
            //   · root 外的绝对路径 -> 剥掉盘符/前导分隔符后**重新拼到 root 下**, 而不是拒绝。
            // 于是 C:/a/b 会落到 <root>/Users 下的 a/b 这种"看着怪但确定"的位置。
            // (代价: 宿主传绝对路径时目录会多一层; 好处是沙箱真的封得住, 逃不出去。)
            const string outside = m_base + "/outside.txt";   // root 之外(m_base 在 m_spaceDir 之上)
            expect("outside absolute path is re-rooted, not rejected", &m_ftCliToSpace,
                    m_ftCliToSpace.pushFile(JZNetFileTrans::kSpaceEndpointId, cliLocal, outside),
                    [this](const JZNetFileTaskResult &) {
                        // 剥盘符后拼到 root 下: <space>/Users 下的 .../.jz_filetrans_test/outside.txt
                        bool found = false;
                        for (const JZFileInfo &e : JZDir(m_spaceDir).entryInfoList(JZDir::Dirs))
                            if (e.fileName() == "Users") found = true;
                        check(found, "reroot", "root 外绝对路径没被剥盘符重拼进沙箱");
                        check(JZFile::exists(m_aDir + "/from_cli.txt"),
                              "reroot", "之前的 push 结果被这次操作破坏了");
                    }, 16);
            break;
        }
        case 16:
        {
            // 错误路径 2: 远端文件不存在 -> 对端回 ok=false + error 原文。
            expectOk("pull missing file fails", &m_ftCliToSpace,
                    m_ftCliToSpace.pullFile(JZNetFileTrans::kSpaceEndpointId, "no_such_file.txt",
                                            m_cliDir + "/nope.txt"),
                    [this](const JZNetFileTaskResult &r) {
                        check(!r.ok, "missing", "拉不存在的文件竟然成功了");
                        check(!r.error.empty(), "missing", "拉不存在的文件没有失败原因");
                        LOG("[FileTrans]   -> 拒绝原因: %s", r.error.c_str());
                    }, 17, false);
            break;
        }
        case 17:
        {
            // 错误路径 3: check_md5 不匹配时必须判失败(两端内容不同)。
            // ⚠ 对照文件要写在**目标端点(space)** 的沙箱里, 否则失败原因会变成
            //   "远端读不出 md5"(文件根本不在那), 测不到真正的 md5 比对分支 ——
            //   第一版就写到 nodeB 目录去了, 白测一轮。
            check(writeFile(m_spaceDir + "/other.txt", "different content\n"),
                  "setup", "写 space/other.txt 失败");
            expectOk("check_md5 mismatch fails", &m_ftCliToSpace,
                    m_ftCliToSpace.checkMd5(JZNetFileTrans::kSpaceEndpointId,
                                            m_aDir + "/big.txt", "other.txt"),
                    [](const JZNetFileTaskResult &r) {
                        check(!r.ok, "md5 mismatch", "md5 不一致却判成功");
                    }, 18, false);
            break;
        }
        case 18:
        {
            // 错误路径 4: startTask 自身失败(本地路径不存在)必须留下原因(lastError),
            // 否则调用方只剩一句"文件传输启动失败", 排查不出是哪一条。
            JZNetFileTaskPtr t = m_ftCliToA.pushFile(kNodeBId, m_cliDir + "/no_such_local.txt", "x.txt");
            check(!t, "lastError", "本地文件不存在时应返回空 task");
            check(!m_ftCliToA.lastError().empty(), "lastError", "启动失败却没留下原因");
            LOG("[FileTrans]   -> 启动失败原因: %s", m_ftCliToA.lastError().c_str());

            JZNetFileTaskPtr t2 = m_ftCliToA.pushDir(kNodeBId, m_cliDir + "/no_such_dir", "xdir");
            check(!t2, "lastError", "本地目录不存在时应返回空 task");
            check(!m_ftCliToA.lastError().empty(), "lastError", "目录启动失败却没留下原因");
            LOG("[FileTrans]   -> 目录启动失败原因: %s", m_ftCliToA.lastError().c_str());
            runStep(20);   // 断链用例挪到最后(步 19), 避免影响后续 client 连接
            break;
        }
        case 19:
        {
            // 断链收口: 传输途中关掉 cli 侧连接 -> 在途任务全部判失败, error = "连接中断"
            // (不能让它永远 Running, 也不能和"对端拒绝"混成同一条原因)。
            expectOk("in-flight task fails on disconnect", &m_ftCliToSpace,
                    m_ftCliToSpace.pushFile(JZNetFileTrans::kSpaceEndpointId,
                                            m_cliDir + "/big.txt", "big_in_space.txt"),
                    [](const JZNetFileTaskResult &r) {
                        check(!r.ok, "break", "断链后在途任务没判失败");
                        check(r.error.find("连接中断") != string::npos,
                              "break", "断链失败原因不对: " + r.error);
                        LOG("[FileTrans]   -> 断链原因: %s", r.error.c_str());
                    }, 24, false);
            // 等 server 开始拉数据(fileDataReq)的那一刻掐断, 保证任务确实在途
            // (不用固定延时: loopback 上 300KB 可能一次性就传完了)
            m_expectDisconnect = true;
            connect(&m_cliToSpace->sigPacketReceive, this, [this](JZNetPackPtr p) {
                if (m_expectDisconnect && p->packetType() == NetPack_fileDataReq)
                    m_cliToSpace->disconnectFromHost();
            });
            break;
        }
        case 20:
        {
            // list_dir 的目录项带尾 '/'(回包约定), 断言要覆盖到 —— 之前只比文件名。
            check(JZDir(m_spaceDir + "/sub").mkpath(m_spaceDir + "/sub"), "setup", "建 sub 失败");
            expect("space list_dir marks dirs with trailing slash", &m_ftCliToSpace,
                    m_ftCliToSpace.listDir(JZNetFileTrans::kSpaceEndpointId, "."),
                    [](const JZNetFileTaskResult &r) {
                        bool found = false;
                        for (const string &f : r.fileList)
                            if (f == "sub/") found = true;
                        check(found, "list_dir slash", "目录项没带尾 '/' (fileList 里找不到 sub/)");
                    }, 21);
            break;
        }
        case 21:
        {
            // pull_dir_sync: 与 push_dir_sync 对称, 本地多出来的文件要删掉。
            // 本地根必须已存在(startTask 会拒), 所以先建一个带"旧文件"的本地根。
            check(JZDir(m_cliDir + "/ltree_sync").mkpath(m_cliDir + "/ltree_sync"),
                  "setup", "建 ltree_sync 失败");
            check(writeFile(m_cliDir + "/ltree_sync/stale.txt", "stale"), "setup", "写 stale.txt 失败");
            expect("cli<-nodeB pull_dir_sync removes stale", &m_ftCliToB,
                    m_ftCliToB.pullDirSync(kNodeBId, "rtree", m_cliDir + "/ltree_sync"),
                    [this](const JZNetFileTaskResult &) {
                        check(!JZFile::exists(m_cliDir + "/ltree_sync/stale.txt"),
                              "pull_dir_sync", "本地多余文件 stale.txt 未删");
                        string a, b;
                        check(readFile(m_cliDir + "/ltree_sync/a.txt", a) && a == "aaa",
                              "pull_dir_sync", "rtree/a.txt 未拉下来");
                        check(readFile(m_cliDir + "/ltree_sync/sub/b.txt", b) && b == "bbb",
                              "pull_dir_sync", "rtree/sub/b.txt 未拉下来");
                    }, 22);
            break;
        }
        case 22:
        {
            // 删除权限: nodeB 的策略**真的**按 access 把关 —— PathDelete 只放行
            // deletable/ 子目录。rmfile 一个别的文件必须被拒, 且原因要带上"禁止删除"。
            check(writeFile(m_bDir + "/keep.txt", "keep"), "setup", "写 keep.txt 失败");
            expectOk("rmfile denied outside deletable dir", &m_ftCliToB,
                    m_ftCliToB.rmfile(kNodeBId, "keep.txt"),
                    [this](const JZNetFileTaskResult &r) {
                        check(r.error.find("禁止删除") != string::npos,
                              "delete access", "拒绝原因没说是删除权限: " + r.error);
                        LOG("[FileTrans]   -> 拒绝原因: %s", r.error.c_str());
                        check(JZFile::exists(m_bDir + "/keep.txt"),
                              "delete access", "被拒后文件竟然没了");
                    }, 23, false);
            break;
        }
        case 23:
        {
            // 同一台节点上, deletable/ 里的文件应当删得掉(权限放行那一侧也要覆盖)。
            check(JZDir(m_bDir + "/deletable").mkpath(m_bDir + "/deletable"), "setup", "建 deletable 失败");
            check(writeFile(m_bDir + "/deletable/gone.txt", "gone"), "setup", "写 gone.txt 失败");
            expect("rmfile allowed inside deletable dir", &m_ftCliToB,
                    m_ftCliToB.rmfile(kNodeBId, "deletable/gone.txt"),
                    [this](const JZNetFileTaskResult &) {
                        check(!JZFile::exists(m_bDir + "/deletable/gone.txt"),
                              "delete allowed", "deletable/gone.txt 未删");
                    }, 19);   // 最后一步: 断链收口(步 19)
            break;
        }
        case 24:
            m_watchdog->stop();
            LOG("[FileTrans] PASS: 全部 %d 步通过 (直连 + nodeA<->nodeB mesh 转发 + 跨轮/边界/错误路径/删除权限)", m_step);
            g_netTestActive = false;
            m_loop->quit();
            break;
        default:
            // 步骤数写错(新增用例没接上)时立刻可见, 而不是被 default 静默当成通过
            LOG("[FileTrans] 未知步骤 %d: runStep 的 case 漏接了", s);
            m_watchdog->stop();
            g_netTestActive = false;
            m_loop->quit();
            break;
        }
    }

    JZEventLoop *m_loop;
    string m_base, m_spaceDir, m_aDir, m_bDir, m_cliDir;
    JZNetServer *m_spaceSrv = nullptr, *m_nodeASrv = nullptr, *m_nodeBSrv = nullptr;
    JZNetClient *m_cliToSpace = nullptr, *m_cliToA = nullptr, *m_cliToB = nullptr;
    JZNetFileTrans m_ftSpace, m_ftNodeA, m_ftNodeB;          // 服务端角色
    JZNetFileTrans m_ftCliToSpace, m_ftCliToA, m_ftCliToB;   // 客户端角色(共享 RouteStore)
    shared_ptr<JZNetFileTrans::RouteStore> m_cliStore;
    JZTimer *m_watchdog = nullptr;
    int m_connected = 0;
    bool m_expectDisconnect = false;   // 用例 19 主动断链: 那次 sigDisconnected 不算异常
    int m_step = 0;
    JZNetFileTrans *m_waitFt = nullptr;
    int m_waitTask = -1;
    function<void(const JZNetFileTaskResult &)> m_onDone;
};

} // namespace

int test_fileTrans()
{
    LOG("########## JZNetFileTrans mesh 文件传输测试 (server + cli + nodeA + nodeB, hello 路由学习) ##########");
    g_netTestActive = true;
    JZEventLoop loop;
    FileTransMeshTest test(&loop);
    loop.exec();
    return 0;
}
