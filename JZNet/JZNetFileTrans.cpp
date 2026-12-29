#include <assert.h>
#include <algorithm>
#include <cctype>
#include <set>
#include "JZDir.h"
#include "JZFileInfo.h"
#include "JZNetFileTrans.h"
#include "JZEventLoop.h"
#include "JZPlatform.h"
#include "JZLog.h"
#include "JZCrypto.h"
#include "JZStd.h"

using namespace std;

JZNetPackFileOperatorReq::JZNetPackFileOperatorReq()
{
    method = Pull;
    taskId = -1;
}

JZNetPackFileOperatorReq::~JZNetPackFileOperatorReq()
{
}

int JZNetPackFileOperatorReq::packetType() const
{
    return NetPack_fileTransReq;
}

void JZNetPackFileOperatorReq::saveToStream(JZDataStream& s) const
{
    saveRoute(s);
    s << method;
    s << taskId;
    s << remoteUrl;
    s << fileList;
    s << fileMd5List;
    s << routeIds;
}

void JZNetPackFileOperatorReq::loadFromStream(JZDataStream& s)
{
    loadRoute(s);
    s >> method;
    s >> taskId;
    s >> remoteUrl;
    s >> fileList;
    s >> fileMd5List;
    s >> routeIds;
}

//JZNetPackFileOperator
JZNetPackFileOperatorRes::JZNetPackFileOperatorRes() 
{
    remoteTaskId = -1;
    ok = false;
    taskId = -1;
}

JZNetPackFileOperatorRes::~JZNetPackFileOperatorRes() 
{
}

int JZNetPackFileOperatorRes::packetType() const
{
    return NetPack_fileTransRes;
}

void JZNetPackFileOperatorRes::saveToStream(JZDataStream& s) const 
{
    saveRoute(s);
    s << taskId;
    s << ok;
    s << remoteTaskId;
    s << error;
    s << fileList;
    s << fileMd5List;
}

void JZNetPackFileOperatorRes::loadFromStream(JZDataStream& s) 
{
    loadRoute(s);
    s >> taskId;
    s >> ok;
    s >> remoteTaskId;
    s >> error;
    s >> fileList;
    s >> fileMd5List;
}

//JZNetPackFileReq
JZNetPackFileReq::JZNetPackFileReq() 
{
    taskId = -1;
    remoteTaskId = -1;
    offset = 0;
    fileIndex = -1;
}

JZNetPackFileReq::~JZNetPackFileReq() 
{
}

int JZNetPackFileReq::packetType() const
{ 
    return NetPack_fileDataReq; 
}

void JZNetPackFileReq::saveToStream(JZDataStream& s) const 
{
    assert(taskId != -1 && remoteTaskId != -1);
    saveRoute(s);
    s << taskId;
    s << remoteTaskId;
    s << fileIndex;
    s << offset;        
}

void JZNetPackFileReq::loadFromStream(JZDataStream& s) 
{
    loadRoute(s);
    s >> taskId;
    s >> remoteTaskId;
    s >> fileIndex;
    s >> offset;    
}

//JZNetPackFileRes
JZNetPackFileRes::JZNetPackFileRes() 
{
    taskId = -1;
    remoteTaskId = -1;
    fileSize = -1;
    fileIndex = -1;
}

JZNetPackFileRes::~JZNetPackFileRes() 
{
}

int JZNetPackFileRes::packetType() const
{ 
    return NetPack_fileDataRes;
}

void JZNetPackFileRes::saveToStream(JZDataStream& s) const 
{
    assert(taskId != -1 && remoteTaskId != -1);
    saveRoute(s);
    s << taskId;
    s << remoteTaskId;
    s << buffer;
    s << fileIndex;
    s << fileSize;
}

void JZNetPackFileRes::loadFromStream(JZDataStream& s) 
{
    loadRoute(s);
    s >> taskId;
    s >> remoteTaskId;
    s >> buffer;
    s >> fileIndex;
    s >> fileSize;
}

//JZNetPackFileResult
JZNetPackFileResult::JZNetPackFileResult()
{
    remoteTaskId = -1;
    isFinish = false;
}

JZNetPackFileResult::~JZNetPackFileResult()
{
}

int JZNetPackFileResult::packetType() const
{
    return NetPack_fileResult;
}

void JZNetPackFileResult::saveToStream(JZDataStream& s) const
{
    saveRoute(s);
    s << remoteTaskId << isFinish << error;
}

void JZNetPackFileResult::loadFromStream(JZDataStream& s)
{
    loadRoute(s);
    s >> remoteTaskId >> isFinish >> error;
}

//JZNetFileTask
JZNetFileTask::JZNetFileTask()
{    
    type = None;
    netId = INVALID_NET_HANDLE;
    taskId = -1;
    remoteTaskId = -1;
    status = Running;
    fileSize = -1;
    offset = 0;
    fileIndex = 0;
    recvTime = JZPlatform::getTickCountMs();
}

//JZNetFileTrans
bool JZNetFileTrans::isFilePack(int type)
{
    return type >= NetPack_filePacketStart && type <= NetPack_filePacketEnd;
}

void JZNetFileTrans::registPack()
{
    JZNetPackManager::instance()->registPack<JZNetPackFileOperatorReq>(NetPack_fileTransReq);
    JZNetPackManager::instance()->registPack<JZNetPackFileOperatorRes>(NetPack_fileTransRes);
    JZNetPackManager::instance()->registPack<JZNetPackFileReq>(NetPack_fileDataReq);
    JZNetPackManager::instance()->registPack<JZNetPackFileRes>(NetPack_fileDataRes);
    JZNetPackManager::instance()->registPack<JZNetPackFileResult>(NetPack_fileResult);
}

static bool learnInto(std::map<int64_t, JZNetFileTrans::Route> &table,
                      int64_t dstId, const JZNetFileTrans::Route &r)
{
    auto it = table.find(dstId);
    if (it != table.end() && it->second.node == r.node && it->second.conn == r.conn)
        return false;
    table[dstId] = r;
    return true;
}

void JZNetFileTrans::setRouteStore(const std::shared_ptr<RouteStore> &store)
{
    m_store = store;
}

void JZNetFileTrans::addRoute(int64_t dstId, JZNetObject *node, uint64_t conn)
{
    if (m_store)
        learnInto(m_store->routes, dstId, Route{ node, conn });
}

void JZNetFileTrans::removeRoutesOfConn(uint64_t conn)
{
    if (!conn || !m_store)
        return;
    auto &table = m_store->routes;
    for (auto it = table.begin(); it != table.end();)
    {
        if (it->second.conn == conn)
            it = table.erase(it);
        else
            ++it;
    }
}

JZNetFileTrans::JZNetFileTrans(JZObject *parent)
    : JZObject(parent)
    , sigTaskFinished(this)
{
	m_client = nullptr;
	m_server = nullptr;
    m_taskId = 0;
    m_store.reset(new RouteStore());   // 默认独享一份
}

JZNetFileTrans::~JZNetFileTrans()
{
}

void JZNetFileTrans::setId(int64_t id, JZNetClient *client)
{
    const bool idChanged = (m_store->localId != id);
    const bool changed = (client != m_client);
    m_store->localId = id;
    m_client = client;
    m_server = nullptr;
    // 传输对象变了才重绑信号(每次重连是新 client 对象); id 单独更新不重绑。
    if (client && changed)
        connect(&client->sigConnected, this, [this]() { sayHello(Route{ m_client, 0 }); });
    if (idChanged && id > 0 && m_client)
        resayHello();
}

void JZNetFileTrans::setId(int64_t id, JZNetServer *server)
{
    const bool idChanged = (m_store->localId != id);
    const bool changed = (server != m_server);
    m_store->localId = id;
    m_server = server;
    m_client = nullptr;
    if (server && changed)
        connect(&server->sigAccept, this, [this](uint64_t conn) { sayHello(Route{ m_server, conn }); });
    if (idChanged && id > 0 && m_server)
        resayHello();
}

void JZNetFileTrans::setLocalId(int64_t id)
{
    // localId 在共享 store 里, 同端点的所有实例自动生效, 不影响进程内其它端点。
    m_store->localId = id;
    if (id > 0 && (m_client || m_server))
        resayHello();
}

void JZNetFileTrans::resayHello()
{
    if (m_client)
        sayHello(Route{ m_client, 0 });
    else if (m_server)
    {
        std::set<uint64_t> conns;
        for (const auto &kv : m_store->routes)
            if (kv.second.node == m_server)
                conns.insert(kv.second.conn);
        for (uint64_t conn : conns)
            sayHello(Route{ m_server, conn });
    }
}

// 连上一条连接后, 把"本端 id + 本表已知全部 id"作为 Hello 广播给它。
void JZNetFileTrans::sayHello(const Route &to)
{
    const int64_t self = m_store->localId;
    JZNetPackFileOperatorReq hello;
    hello.srcId = self;
    hello.dstId = 0;            // 直连对端(不进路由表查询)
    hello.method = FileTaskType::Hello;
    hello.taskId = 0;
    if (self > 0)
        hello.routeIds.push_back(self);
    for (const auto &kv : m_store->routes)
        hello.routeIds.push_back(kv.first);
    if (auto *c = dynamic_cast<JZNetClient*>(to.node))
        c->sendPacket(&hello);
    else if (auto *s = dynamic_cast<JZNetServer*>(to.node))
        s->sendPacket(to.conn, &hello);
}

// 收到对端 Hello: 合并"对端 id + 它广播的全部路由"到本端点路由表(next hop = 来源连接),
// 有新增就向其它连接再广播一次, 让整张网逐步收敛出全局表。
void JZNetFileTrans::dealHello(uint64_t net_id, JZNetPackFileOperatorReq *req)
{
    const int64_t self = m_store->localId;
    // self==0(本地 id 尚未下发)也要学邻居路由: 只要求来源连接有效, 排除 id==self 即可。
    Route from = m_server ? Route{ m_server, net_id } : Route{ m_client, 0 };
    if (!from.node)
        return;

    bool changed = false;
    if (req->srcId > 0)
        changed |= learnInto(m_store->routes, req->srcId, from);
    for (int64_t id : req->routeIds)
        if (id > 0 && id != self)
            changed |= learnInto(m_store->routes, id, from);

    LOG_FMT_I("FileTrans hello: peer=%lld routes=%u changed=%d (self=%lld, conn=%llu)",
              (long long)req->srcId, (unsigned)req->routeIds.size(), changed ? 1 : 0,
              (long long)self, (unsigned long long)net_id);

    // 仅在学到新路由时扩散, 避免广播风暴; 排除来源连接防止原路回灌。
    if (changed)
    {
        std::set<std::pair<JZNetObject*, uint64_t>> sent;
        sent.insert({ from.node, from.conn });
        for (const auto &kv : m_store->routes)
        {
            auto key = std::make_pair(kv.second.node, kv.second.conn);
            if (!kv.second.node || !sent.insert(key).second)
                continue;
            sayHello(kv.second);
        }
    }
}

void JZNetFileTrans::setRootDir(string path)
{
    if (path.empty())
        m_path.clear();
    else
        m_path = JZFileInfo::weaklyCanonicalPath(JZDir(path).absolutePath());
}

string JZNetFileTrans::rootDir() const
{
    return m_path;
}

void JZNetFileTrans::setPathPolicy(PathPolicy policy)
{
    m_pathPolicy = policy;
}

string JZNetFileTrans::resolvePath(const string &path, int access, string &error)
{
    error.clear();
    // 客户端只解析本机路径(工具侧已审过); 远端路径由服务端角色的策略判。
    if (!m_server)
        return fullPath(path);

    if (!m_pathPolicy)
    {
        error = "路径策略未配置";
        return string();
    }

    string resolved;
    if (!m_pathPolicy(path, access, resolved, error) || resolved.empty())
    {
        if (error.empty())
            error = "路径被策略拒绝: " + path;
        return string();
    }
    return resolved;
}

string JZNetFileTrans::fullPath(string path)
{
    if (m_path.empty())
        return path;

    string root = JZFileInfo::weaklyCanonicalPath(m_path);

    string candidate;
    if (JZDir::isAbsolutePath(path))
    {
        // 已在沙箱根目录内的绝对路径(如本端 startTask 已解析过的路径)直接原样返回,
        // 避免二次剥盘符重拼出 root/root/... 的双层路径
        string abs = JZFileInfo::weaklyCanonicalPath(path);
        if (abs == root || str_startsWith(abs, root + "/"))
            return abs;

        // 不信任沙箱外的绝对路径: 忽略其绝对性, 当作相对 m_path 的路径处理,
        // 去掉可能的盘符(C:)与前导分隔符后再拼到沙箱根目录下
        string p = path;
        if (p.size() >= 2 && isalpha((unsigned char)p[0]) && p[1] == ':')
            p = p.substr(2);
        while (!p.empty() && (p[0] == '/' || p[0] == '\\'))
            p = p.substr(1);
        candidate = JZDir(m_path).absoluteFilePath(p);
    }
    else
    {
        candidate = JZDir(m_path).absoluteFilePath(path);
    }

    // 归一化(折叠 . / ..)后, 必须仍位于沙箱根目录内, 否则判定为路径穿越, 返回空
    candidate = JZFileInfo::weaklyCanonicalPath(candidate);
    if (candidate != root && !str_startsWith(candidate, root + "/"))
        return string();

    return candidate;
}

void JZNetFileTrans::closeConn(uint64_t net_id)
{
    auto it = m_tasks.begin();
    while (it != m_tasks.end())
    {
        if (it->second->netId == net_id)
        {
            const int tid = it->second->taskId;
            LOG_FMT_I("FileTrans closed task = %d", tid);

            it->second->status = JZNetFileTask::Error;
            it->second->error = "连接中断";
            const std::string error = it->second->error;
            it = m_tasks.erase(it);

            // 连接断开: 在途任务全部判失败并通知等待方(带上原因, 别和路径拒绝混为一谈)
            JZNetFileTaskResult result;
            result.taskId = tid;
            result.ok = false;
            result.error = error;
            sigTaskFinished.emit(result);
        }
        else
            it++;
    }
}

bool JZNetFileTrans::recvPack(uint64_t net_id, JZNetPackPtr pack)
{    
    routePack(pack, net_id);
    return true;
}

// 按 dstId 分拣: 命中本端 id → dealPack; 否则按路由表转发(不建 task)。
void JZNetFileTrans::routePack(JZNetPackPtr pack, uint64_t net_id)
{
    if (!isFilePack(pack->packetType()))
        return;

    LOG_FMT_I("JZNetFileTrans recvPack %d", pack->packetType());
    auto *base = static_cast<JZNetPackFileBase*>(pack.get());
    if (pack->packetType() == NetPack_fileTransReq)
    {
        auto *req = static_cast<JZNetPackFileOperatorReq*>(pack.get());
        if (req->method == FileTaskType::Hello)
        {
            dealHello(net_id, req);
            return;
        }
    }
    if (base->dstId == m_store->localId)
        dealPack(net_id, pack);
    else
        forwardPack(base, pack.get(), net_id);
}

// 发出一个文件包: 按 dstId 查路由表, 从对应连接发出; 查不到就丢弃(只告警, 不建本地 task)。
// fromConn=0 表示本端发起(无来源连接); >0 表示转发(用于避免原路发回成环)。
void JZNetFileTrans::forwardPack(const JZNetPackFileBase *base, const JZNetPack *pack, uint64_t fromConn)
{
    auto it = m_store->routes.find(base->dstId);
    if (it == m_store->routes.end() || !it->second.node)
    {
        LOG_FMT_W("JZNetFileTrans no route to %lld (from conn=%llu)",
                  (long long)base->dstId, (unsigned long long)fromConn);
        return;
    }
    Route r = it->second;
    // 防原路回灌成环: 下一跳就是"这条包进来的那条连接"时丢掉。
    // client 角色的 node/conn 恒为 (m_client, 0), 与 server 侧同样要判 —— 否则
    // A->cli->B 与 B->cli->A 的路由被 learnInto 覆盖成原路时会来回弹。
    const bool sameHop = fromConn
        && ((m_server && r.node == m_server && r.conn == fromConn)
            || (m_client && r.node == m_client && r.conn == fromConn));
    if (sameHop)
    {
        LOG_FMT_W("JZNetFileTrans drop loop to %lld on conn=%llu",
                  (long long)base->dstId, (unsigned long long)fromConn);
        return;
    }
    if (auto *c = dynamic_cast<JZNetClient*>(r.node))
        c->sendPacket(pack);
    else if (auto *s = dynamic_cast<JZNetServer*>(r.node))
        s->sendPacket(r.conn, pack);
}


std::string JZNetFileTrans::fileKey(const std::string &filepath)
{
    // MD5 只吃字节流, 读块给到 32KB: 1KB 的块对大文件是纯 syscall/循环开销。
    constexpr int64_t len = 32 * 1024;

    JZFile file;
    if(!file.open(filepath.c_str(), "rb"))
        return std::string();

    JZCrypto::MD5_CTX ctx;
    JZCrypto::MD5_Init(&ctx);

    char buffer[32 * 1024];
    while (true)
    {
        int64_t size = file.read(buffer, len);
        if (size <= 0)
            break;

        JZCrypto::MD5_Update(&ctx, buffer, (int)size);
    }

    unsigned char md5[16];
    JZCrypto::MD5_Final(md5, &ctx);
    file.close();

    // toHex() 出来的全是 ASCII, 不必再过一遍 utf8 解码
    const JZByteArray hex = JZByteArray((char*)md5, 16).toHex();
    return std::string(hex.constData(), (size_t)hex.size());
}

// 远端这次操作需要什么权限: push/建目录 = 写; pull/列目录/校验 = 读;
// 删除额外还给 Delete 位 —— 宿主的安全底线通常禁止删工作区外的文件。
static int fileOpAccess(FileTaskType method)
{
    using Access = JZNetFileTrans::PathAccess;
    switch (method)
    {
    case Push:       case PushDir:       case PushDirSync: case MkDir:
        return Access::PathWrite;
    case RmDir:      case RmFile:
        return Access::PathWrite | Access::PathDelete;
    case Pull:       case PullDir:       case PullDirSync:
    case CheckMd5:   case ListDir:
        return Access::PathRead;
    default:
        return Access::PathRead;
    }
}

// pull_dir_sync 用相对路径对齐两端目录: 统一分隔符、去根目录前缀。
static string syncNormalizeRel(string rel)
{
    for (size_t i = 0; i < rel.size(); i++)
        if (rel[i] == '\\') rel[i] = '/';
    while (!rel.empty() && rel[0] == '/')
        rel.erase(rel.begin());
    while (rel.size() >= 2 && rel[0] == '.' && rel[1] == '/')
        rel.erase(0, 2);
    return rel;
}

static string syncRelFromAbs(const string &path, const string &root)
{
    string p = syncNormalizeRel(path);
    string r = syncNormalizeRel(root);
    while (r.size() > 1 && r[r.size() - 1] == '/')
        r.erase(r.size() - 1);
    if (p == r)
        return string();
    if (str_startsWith(p, r + "/"))
        return p.substr(r.size() + 1);
    return string();   // 不在根下, 调用方按"越界"处理
}

void JZNetFileTrans::dealOpReq(uint64_t net_id, JZNetPackFileOperatorReq *req)
{
    JZNetPackFileOperatorRes res;
    JZNetFileTaskPtr task = JZNetFileTaskPtr(new JZNetFileTask());
    task->taskId = m_taskId++;
    task->remoteTaskId = req->taskId;
    task->netId = net_id;

    string pathError;
    string remote_path = resolvePath(req->remoteUrl, fileOpAccess((FileTaskType)req->method), pathError);
    bool ret = false;
    if (remote_path.empty())
    {
        LOG_FMT_W("FileTrans remote path denied: %s (%s)", req->remoteUrl.c_str(), pathError.c_str());
        res.error = pathError;
        goto req_end;
    }
    if (req->method == FileTaskType::Push)
    {
        task->type = FileTaskType::Pull;
        task->fileList = req->fileList;
        task->fileMd5List = req->fileMd5List;
        m_tasks[task->taskId] = task;
        ret = true;
    }
    else if (req->method == FileTaskType::Pull)
    {
        task->type = FileTaskType::Push;
        task->fileList = req->fileList;
        task->fileMd5List = req->fileMd5List;
        m_tasks[task->taskId] = task;
        ret = true;
    }
    else if (req->method == FileTaskType::PushDir)
    {
        task->type = FileTaskType::PullDir;
        task->fileList = req->fileList;
        task->fileMd5List = req->fileMd5List;
        m_tasks[task->taskId] = task;
        ret = true;
    }
    else if (req->method == FileTaskType::PushDirSync)
    {
        vector<string> fileList;
        vector<string> fileMd5List;
        JZDir dir;
        if (!dir.exists(remote_path))
            dir.mkpath(remote_path);   // 递归建(群空间目录可能多层)

        if (getFileList(remote_path, fileList, fileMd5List, true))
        {
            // req->fileList/fileList 都是相对 root 的路径; getFileList 返回的 fileList 是绝对路径。
            // 只把"用于比对"的那份转成绝对路径, 不要原地改写 req->fileList —— 它后面还要作为
            // task->fileList 交给 sendFileReq, 那里会再 fullPath() 一次。绝对值再过一次 fullPath
            // 会去掉盘符/前导斜杠后重新拼到 root 下, 造成双层路径(实测文件落到 root/root/...)且
            // 删不掉多余文件。
            vector<string> absReqList;
            absReqList.reserve(req->fileList.size());
            for (size_t i = 0; i < req->fileList.size(); i++)
            {
                string itemError;
                string abs = resolvePath(req->fileList[i], PathWrite, itemError);
                if (abs.empty())
                {
                    LOG_FMT_W("FileTrans sync path denied: %s (%s)", req->fileList[i].c_str(), itemError.c_str());
                    ret = false;
                    goto req_end;
                }
                absReqList.push_back(abs);
            }

            // 删除远端多余文件(fileList[i] 已是绝对路径, 不再过 fullPath 重拼)
            for (size_t i = 0; i < fileList.size(); i++)
            {
                if (!vec_contains(absReqList, fileList[i]))
                {
                    const string &local_path = fileList[i];
                    if (!JZFile::exists(local_path))
                        continue;

                    // 按"删除"再审一次: 区外/授信目录即便可写也不许删
                    string itemError;
                    string checked = resolvePath(local_path, PathWrite | PathDelete, itemError);
                    if (checked.empty())
                    {
                        LOG_FMT_W("FileTrans delete denied: %s (%s)", local_path.c_str(), itemError.c_str());
                        ret = false;
                        goto req_end;
                    }

                    if (fileMd5List[i] == "dir")
                        ret = JZDir(local_path).removeRecursively();
                    else
                        ret = JZFile::remove(local_path);

                    if (!ret)
                    {
                        LOG_FMT_W("JZNetFileTrans remove file %s failed", local_path.c_str());
                        goto req_end;
                    }
                }
            }

            for (size_t remote_idx = 0; remote_idx < req->fileList.size(); remote_idx++)
            {
                int local_idx = vec_indexOf(fileList, absReqList[remote_idx]);
                // task->fileList 保持相对路径, 由 sendFileReq 统一 fullPath 一次
                task->fileList.push_back(req->fileList[remote_idx]);
                if (local_idx != -1 && fileMd5List[local_idx] == req->fileMd5List[remote_idx])
                    task->fileMd5List.push_back("pass");
                else
                    task->fileMd5List.push_back(req->fileMd5List[remote_idx]);
            }            

            task->type = FileTaskType::PullDirSync;
            m_tasks[task->taskId] = task;
            ret = true;
        }
        else
        {
            LOG_FMT_E("FileTrans getFileList %s failed", remote_path.c_str());
            ret = false;
        }
    }
    else if (req->method == FileTaskType::PullDir || req->method == FileTaskType::PullDirSync)
    {
        // 对端要把这个目录拉过去(pull_dir 只加不删, pull_dir_sync 还会删本地多余文件):
        // 本端是数据发送方, 只回清单+md5, 由发起方按需 sendFileReq 取文件。
        vector<string> files, md5s;
        if (!getFileList(remote_path, files, md5s, true))
        {
            LOG_FMT_E("FileTrans getFileList %s failed", remote_path.c_str());
            ret = false;
            goto req_end;
        }
        const size_t pre = remote_path.size();
        for (size_t i = 0; i < files.size(); i++)
        {
            string rel = files[i].substr(pre);
            res.fileList.push_back(syncNormalizeRel(rel));
        }
        res.fileMd5List = md5s;
        // 本端是数据发送方: 不主动 sendFileReq, 等发起方按清单来取
        task->type = (req->method == FileTaskType::PullDir)
            ? FileTaskType::PushDir : FileTaskType::PushDirSync;
        task->fileList = files;
        task->fileMd5List = md5s;
        m_tasks[task->taskId] = task;
        ret = true;
    }
    else if (req->method == FileTaskType::CheckMd5)
    {
        // 发起方必须带上它算出的 md5: 空清单/空元素都算失败(否则 [0] 直接越界)
        if (req->fileMd5List.empty() || req->fileMd5List[0].empty())
        {
            LOG_FMT_W("FileTrans check_md5: 对端没给 md5 (remote=%s)", req->remoteUrl.c_str());
            res.error = "对端未提供 md5";
            ret = false;
            goto req_end;
        }

        const string remote_md5 = fileKey(remote_path);
        if (remote_md5.empty())
        {
            LOG_FMT_W("FileTrans check_md5 open failed: %s", remote_path.c_str());
            res.error = "远端文件读不出 md5: " + req->remoteUrl;
            ret = false;
            goto req_end;
        }
        ret = (remote_md5 == req->fileMd5List[0]);
        if (!ret)
        {
            LOG_FMT_W("FileTrans check_md5 mismatch: %s (local=%s remote=%s)",
                      req->remoteUrl.c_str(), req->fileMd5List[0].c_str(), remote_md5.c_str());
            res.error = "md5 不一致";
        }
    }
    else if (req->method == FileTaskType::MkDir)
    {
        JZDir dir(m_path);
        if (!dir.exists(remote_path))
            ret = dir.mkpath(remote_path);   // 递归建(群空间目录可能多层)
        else
            ret = true;

        if(!ret)
            LOG_FMT_E("FileTrans mkdir %s failed", remote_path.c_str());
    }
    else if (req->method == FileTaskType::RmDir)
    {
        JZDir dir(m_path);
        if (dir.exists(remote_path))
            ret = dir.rmdir(remote_path);
        else
            ret = true;

        if (!ret)
            LOG_FMT_E("FileTrans rmdir %s failed", remote_path.c_str());
    }
    else if (req->method == FileTaskType::RmFile)
    {
        ret = JZFile::remove(remote_path);
    }
    else if (req->method == FileTaskType::ListDir)
    {
        vector<string> fileList;
        vector<string> fileMd5List;
        if (getFileList(remote_path, fileList, fileMd5List, false))
        {
            // 回包只给相对路径(去 remote_path 前缀); 目录带尾'/'
            const size_t pre = remote_path.size();
            for (size_t i = 0; i < fileList.size(); i++)
            {
                string rel = fileList[i].substr(pre);
                while (!rel.empty() && (rel[0] == '/' || rel[0] == '\\'))
                    rel = rel.substr(1);
                if (fileMd5List[i] == "dir")
                    rel += "/";
                res.fileList.push_back(rel);
            }
            ret = true;
        }
        else
        {
            LOG_FMT_E("FileTrans listDir %s failed", remote_path.c_str());
            ret = false;
        }
        task->type = FileTaskType::ListDir;   // 纯查询: 不需要 sendFileReq
    }

req_end:
    res.ok = ret;
    res.taskId = task->taskId;
    res.remoteTaskId = task->remoteTaskId;
    res.srcId = m_store->localId;
    res.dstId = req->srcId;
    task->peerId = req->srcId;
    sendPack(net_id, &res);
    if (ret && (task->type == FileTaskType::Pull
        || task->type == FileTaskType::PullDir
        || task->type == FileTaskType::PullDirSync)) //对方请求push
    {
        sendFileReq(task.get());
    }
}

void JZNetFileTrans::dealOpRes(uint64_t net_id, JZNetPackFileOperatorRes *res)
{
    int task_id = getLocalTaskId(res);
    // 任务可能已被 closeConn(断链)或上一次 taskFinish 摘掉: 这时 m_tasks[task_id] 会插进一个
    // 空 shared_ptr, 紧接着解引用就崩。与 dealPack 同样先查一遍。
    if (!map_contains(m_tasks, task_id))
    {
        LOG_FMT_W("FileTrans invaild task_id = %d (res)", task_id);
        return;
    }
    JZNetFileTask *task = m_tasks[task_id].get();
    if (res->ok)
    {
        task->remoteTaskId = res->taskId;
        if (res->srcId)
            task->peerId = res->srcId;
        if (task->type == FileTaskType::Pull)   //对方push 或 我方pull
        {
            sendFileReq(task);
        }
        else if (task->type == FileTaskType::Push)
        {
            
        }
        else if (task->type == FileTaskType::PullDir || task->type == FileTaskType::PullDirSync)
        {
            // startTask 时 task->fileList[0] 存的是本地目录根; 对端回的是它的文件清单+md5。
            // pull_dir 只加不删(不删本地多余文件、不按 md5 跳过), pull_dir_sync 额外删多余+按 md5 跳过。
            // 两者都按远端清单把要拉的文件排进 task, 走同一套 sendFileReq。
            const bool sync = (task->type == FileTaskType::PullDirSync);
            const string localRoot = task->fileList.empty() ? string() : task->fileList[0];
            if (localRoot.empty())
            {
                LOG_FMT_W("FileTrans pull_dir: local root empty");
                taskFinish(task->taskId, JZNetFileTask::Error);
                return;
            }
            vector<string> localFiles, localMd5s;
            if (!getFileList(localRoot, localFiles, localMd5s, true))
            {
                LOG_FMT_W("FileTrans getFileList %s failed", localRoot.c_str());
                taskFinish(task->taskId, JZNetFileTask::Error);
                return;
            }

            vector<string> remoteRel;
            remoteRel.reserve(res->fileList.size());
            for (size_t i = 0; i < res->fileList.size(); i++)
                remoteRel.push_back(syncNormalizeRel(res->fileList[i]));

            // 本地有、远端没有 => 删掉(仅 sync 模式, 根目录本身不删)
            if (sync)
            {
                for (size_t i = 0; i < localFiles.size(); i++)
                {
                    const string rel = syncRelFromAbs(localFiles[i], localRoot);
                    if (rel.empty() || vec_contains(remoteRel, rel))
                        continue;
                    if (!JZFile::exists(localFiles[i]))
                        continue;
                    bool ok = false;
                    if (localMd5s[i] == "dir")
                        ok = JZDir(localFiles[i]).removeRecursively();
                    else
                        ok = JZFile::remove(localFiles[i]);
                    if (!ok)
                    {
                        LOG_FMT_W("FileTrans pull_dir_sync remove %s failed", localFiles[i].c_str());
                        taskFinish(task->taskId, JZNetFileTask::Error);
                        return;
                    }
                }
            }

            // 远端清单 -> 本地目标路径; sync 模式 md5 相同打 pass, 其余交给 sendFileReq 拉
            vector<string> targets, md5s;
            targets.reserve(remoteRel.size());
            md5s.reserve(remoteRel.size());
            for (size_t i = 0; i < remoteRel.size(); i++)
            {
                const string rel = remoteRel[i];
                const string target = rel.empty() ? localRoot : (localRoot + "/" + rel);
                targets.push_back(target);

                // 两端同路径但类型不同(文件 vs 目录)时先清掉本地那个, 否则后面 open/mkpath 必失败
                JZFileInfo existing(target);
                if (existing.exists())
                {
                    const string remoteMd5Type = (i < res->fileMd5List.size()) ? res->fileMd5List[i] : string();
                    if (remoteMd5Type == "dir" && !existing.isDir())
                        JZFile::remove(target);
                    else if (remoteMd5Type != "dir" && existing.isDir())
                        JZDir(target).removeRecursively();
                }

                const string remoteMd5 = (i < res->fileMd5List.size()) ? res->fileMd5List[i] : string();
                if (remoteMd5 == "dir")
                {
                    md5s.push_back("dir");
                    continue;
                }
                if (!sync)
                {
                    md5s.push_back(remoteMd5);   // pull_dir: 不按 md5 跳过, 全部覆盖拉取
                    continue;
                }
                string localMd5;
                for (size_t j = 0; j < localFiles.size(); j++)
                {
                    if (syncRelFromAbs(localFiles[j], localRoot) == rel)
                    {
                        localMd5 = localMd5s[j];
                        break;
                    }
                }
                md5s.push_back((!remoteMd5.empty() && localMd5 == remoteMd5) ? "pass" : remoteMd5);
            }
            task->fileList = targets;
            task->fileMd5List = md5s;
            sendFileReq(task);
        }
        else if (task->type == FileTaskType::PushDir || task->type == FileTaskType::PushDirSync)
        {
        }
        else if (task->type == FileTaskType::ListDir)
        {
            // 结果在 res.fileList(相对路径), 拷进 task 供调用方读, 然后 finish
            task->fileList = res->fileList;
            task->fileMd5List.clear();
            taskFinish(task->taskId, JZNetFileTask::Finish);
        }
        else
        {
            //其他task直接finish
            taskFinish(task->taskId, JZNetFileTask::Finish);
        }
    }
    else
    {
        LOG_FMT_W("FileTrans remote task id = %d error: %s", task->remoteTaskId,
                  res->error.c_str());
        // 对端拒绝(越界/找不到文件等)的原文在 res->error, 一路带到工具回包
        task->error = res->error.empty() ? std::string("节点侧拒绝") : res->error;
        taskFinish(task->taskId, JZNetFileTask::Error, false);
    }
}

void JZNetFileTrans::dealPack(uint64_t net_id, JZNetPackPtr pack)
{
    if (pack->packetType() == NetPack_fileTransReq)
    {
        auto req = (JZNetPackFileOperatorReq*)pack.get();
        dealOpReq(net_id, req);        
    }
    else
    {
        int task_id = getLocalTaskId(pack.get());
        if (!map_contains(m_tasks, task_id))
        {
            LOG_FMT_W("FileTrans invaild task_id = %d", task_id);
            return;
        }

        JZNetFileTask *task = m_tasks[task_id].get();
        task->recvTime = JZPlatform::getTickCountMs();
        if (pack->packetType() == NetPack_fileTransRes)
        {            
            auto res = static_cast<JZNetPackFileOperatorRes*>(pack.get());
            dealOpRes(net_id, res);            
        }
        else if (pack->packetType() == NetPack_fileResult)
        {
            JZNetPackFileResult *file_ret = static_cast<JZNetPackFileResult*>(pack.get());
            if(!file_ret->isFinish)
            {
                LOG_FMT_W("FileTrans remote task id = %d error: %s",
                          task->remoteTaskId, file_ret->error.c_str());
                task->error = file_ret->error.empty() ? string("远端执行失败") : file_ret->error;
            }
            taskFinish(task->taskId, file_ret->isFinish? JZNetFileTask::Finish : JZNetFileTask::Error, false);
        }
        else if (pack->packetType() == NetPack_fileDataReq)
        {
            LOG_I("NetPack_fileDataReq");

            assert(task->remoteTaskId != -1);
            auto req = static_cast<JZNetPackFileReq*>(pack.get());

            // fileIndex 来自包体: 与 fileList 长度不一致时必须挡住, 否则下面直接越界
            if (req->fileIndex < 0 || req->fileIndex >= (int32_t)task->fileList.size())
            {
                LOG_FMT_W("FileTrans bad fileIndex = %d (size = %u, task = %d)",
                          req->fileIndex, (unsigned)task->fileList.size(), task->taskId);
                task->error = "fileIndex 越界";
                taskFinish(task->taskId, JZNetFileTask::Error);
                return;
            }

            // 打不开/读不出都要给原因: 之前只 LOG 一行, 上层拿到的 error 是空串,
            // 调用方看到"任务失败"却不知道是文件不存在、没权限还是路径被策略拒。
            auto fail = [this, task](const string &what) {
                task->error = what.empty() ? string("读文件失败") : what;
                taskFinish(task->taskId, JZNetFileTask::Error);
            };

            bool ok = true;
            JZNetPackFileRes res;
            if (req->offset == 0)
            {
                assert(!task->file.isOpen());

                string filepath = task->fileList[req->fileIndex];
                string itemError;
                filepath = resolvePath(filepath, PathRead, itemError);
                if (filepath.empty())
                {
                    LOG_FMT_W("FileTrans read path denied: %s (%s)",
                              task->fileList[req->fileIndex].c_str(), itemError.c_str());
                    fail("读权限被拒: " + task->fileList[req->fileIndex]);
                    return;
                }
                if (!task->file.open(filepath, "rb"))
                {
                    LOG_FMT_W("FileTrans open file %s failed", filepath.c_str());
                    fail("远端打不开文件: " + task->fileList[req->fileIndex]);
                    return;
                }
                task->fileIndex = req->fileIndex;
                task->fileSize = task->file.size();
                res.fileSize = task->fileSize;
            }
            if (ok)
            {
                res.buffer = task->file.read(m_eachRoundSize);
                task->offset += res.buffer.size();
                // 判尾只看"够不够到文件尾": 用 == 比会在文件大小正好是 m_eachRoundSize 的
                // 整数倍、或读出的块比预期短时误判成失败。
                if (res.buffer.size() < m_eachRoundSize && task->offset < task->fileSize)
                {
                    ok = false;
                    task->error = "读文件不完整(短读)";
                    LOG_FMT_W("FileTrans read file short: offset = %lld, fileSize = %lld",
                              (long long)task->offset, (long long)task->fileSize);
                }
            }
            
            if (ok)
            {                
                res.srcId = m_store->localId;
                res.dstId = req->srcId;
                res.taskId = task->remoteTaskId;
                res.remoteTaskId = task->remoteTaskId;
                res.fileIndex = task->fileIndex;
                sendPack(net_id, &res);

                if (task->offset == task->fileSize)
                {
                    task->offset = 0;
                    task->fileSize = -1;
                    task->fileIndex = -1;
                    task->file.close();
                }
            }
            else
            {
                if (task->error.empty())
                    task->error = "读文件失败";
                taskFinish(task->taskId, JZNetFileTask::Error);
            }
        }
        else if (pack->packetType() == NetPack_fileDataRes)
        {
            auto data_res = static_cast<JZNetPackFileRes*>(pack.get());

            assert(task->remoteTaskId != -1);
            assert(task->fileIndex == data_res->fileIndex);              
            if (task->offset == 0)
                task->fileSize = data_res->fileSize;
            
            task->file.write(data_res->buffer);
            task->offset += data_res->buffer.size();                
            sendFileReq(task);                        
        }
    }
}

bool JZNetFileTrans::getFileList(string local_dir, vector<string> &outFileList, vector<string> &outFileMd5List, bool calcMd5)
{
    JZDir dir(local_dir);
    if (!dir.exists())
        return false;

    outFileList.push_back(local_dir);
    outFileMd5List.push_back("dir");

    auto file_list = dir.entryInfoList();
    for (int i = 0; i < (int)file_list.size(); i++)
    {
        if (file_list[i].isDir())
        {
            if (!getFileList(file_list[i].filePath(), outFileList, outFileMd5List, calcMd5))
                return false;
        }
        else
        {
            outFileList.push_back(file_list[i].filePath());

            // calcMd5=false 只要清单(push_dir / list_dir 这类不比对内容的场景):
            // 用 "-" 占位, 省掉"把整棵树都算一遍 md5"的开销 —— 大目录(带 .git / node_modules)
            // 之前会无条件全算, 一次 list_dir 就是一次全量磁盘读。
            if (!calcMd5)
            {
                outFileMd5List.push_back("-");
                continue;
            }

            string md5 = fileKey(file_list[i].filePath());
            if (md5.size() != 32)
            {
                LOG_FMT_W("FileTrans fileKey %s failed (md5 len = %u)",
                          file_list[i].filePath().c_str(), (unsigned)md5.size());
                return false;
            }

            outFileMd5List.push_back(md5);
        }
    }
    return true;
}

bool JZNetFileTrans::getTaskFileList(JZNetFileTask *task, string local_dir, string remote_dir, vector<string> &remoteFileList, bool calcMd5)
{
    vector<string> outFileList;
    vector<string> outFileMd5List;
    if (!getFileList(local_dir, outFileList, outFileMd5List, calcMd5))
        return false;
    
    task->fileList = outFileList;
    task->fileMd5List = outFileMd5List;

    int pre = (int)local_dir.size();
    for (int i = 0; i < (int)outFileList.size(); i++)
    {
        string remote = remote_dir + outFileList[i].substr(pre);
        remoteFileList.push_back(remote);
    }
    return true;
}

JZNetFileTaskPtr JZNetFileTrans::startTask(int64_t dstId, FileTaskType task_type, string localUrl, string remoteUrl)
{
    m_lastError.clear();

    string local_path = fullPath(localUrl);

    JZNetFileTaskPtr task = JZNetFileTaskPtr(new JZNetFileTask());
    task->taskId = m_taskId++;
    task->netId = 0;            // mesh 下按 dstId 路由, 不再用连接句柄
    task->peerId = dstId;       // 目标端点全局 id
    task->type = task_type;         

    JZNetPackFileOperatorReq req;
    req.srcId = m_store->localId;
    req.dstId = dstId;
    req.method = task_type;
    req.taskId = task->taskId;
    req.remoteUrl = remoteUrl;

    if (task_type == FileTaskType::Push)
    {
        JZFileInfo info(local_path);
        if (!info.exists() || info.isDir())
        {
            m_lastError = "本地文件不存在或不是文件: " + localUrl;
            return JZNetFileTaskPtr();
        }

        req.fileList.push_back(remoteUrl);
        req.fileMd5List.push_back(string());

        task->fileList.push_back(local_path);
        task->fileMd5List = req.fileMd5List;
    }
    else if(task_type == FileTaskType::Pull)
    {
        req.fileList.push_back(remoteUrl);
        req.fileMd5List.push_back(string());

        task->fileList.push_back(local_path);
        task->fileMd5List = req.fileMd5List;
    }        
    else if (task_type == FileTaskType::PushDir)
    {
        vector<string> remoteFileList;
        if(!getTaskFileList(task.get(), localUrl, remoteUrl, remoteFileList, false))
        {
            m_lastError = "本地目录读不出文件清单: " + localUrl;
            return JZNetFileTaskPtr();
        }

        req.fileList = remoteFileList;
        req.fileMd5List = task->fileMd5List;
    }
    else if (task_type == FileTaskType::PullDir || task_type == FileTaskType::PullDirSync)
    {
        // 本地目录必须已存在(与 pull_dir_sync 对称)。先借 fileList[0] 记住本地根,
        // 收到对端清单后在 dealOpRes 里重建为实际拉取目标。
        if (!JZDir(local_path).exists())
        {
            m_lastError = "本地目录不存在: " + localUrl;
            return JZNetFileTaskPtr();
        }
        task->fileList.push_back(local_path);
    }
    else if (task_type == FileTaskType::PushDirSync)
    {
        vector<string> remoteFileList;
        if (!getTaskFileList(task.get(), localUrl, remoteUrl, remoteFileList, true))
        {
            m_lastError = "本地目录读不出文件清单: " + localUrl;
            return JZNetFileTaskPtr();
        }

        req.fileList = remoteFileList;
        req.fileMd5List = task->fileMd5List;
    }
    else if (task_type == FileTaskType::CheckMd5)
    {
        string localFileMd5 = fileKey(local_path);
        if (localFileMd5.empty())
        {
            m_lastError = "本地文件读不出 md5(不存在或不可读): " + localUrl;
            return JZNetFileTaskPtr();
        }

        req.fileList.push_back(remoteUrl);
        req.fileMd5List.push_back(localFileMd5);
    }
    else if (task_type == FileTaskType::ListDir)
    {
        req.remoteUrl = remoteUrl;   // 远端目录(相对 root); 结果在回包 fileList
        task->fileList.clear();
    }
    else if (task_type == FileTaskType::MkDir)
    {
    }
    else if (task_type == FileTaskType::RmDir)
    {

    }    
    else if (task_type == FileTaskType::RmFile)
    {

    }
    else
    {
        JZ_UNREACHABLE();
    }

    m_tasks[task->taskId] = task;
    sendPack(0, &req);
    return task;
}

JZNetFileTaskPtr JZNetFileTrans::checkMd5(int64_t dstId, string localUrl, string remoteUrl)
{
    return startTask(dstId, FileTaskType::CheckMd5, localUrl, remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::mkdir(int64_t dstId, string remoteUrl)
{
    return startTask(dstId, FileTaskType::MkDir, string(), remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::rmdir(int64_t dstId, string remoteUrl)
{
    return startTask(dstId, FileTaskType::RmDir, string(), remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::rmfile(int64_t dstId, string remoteUrl)
{
    return startTask(dstId, FileTaskType::RmFile, string(), remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::pushFile(int64_t dstId,string localUrl, string remoteUrl)
{
    return startTask(dstId, FileTaskType::Push, localUrl, remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::pullFile(int64_t dstId, string remoteUrl, string localUrl)
{
    return startTask(dstId, FileTaskType::Pull, localUrl, remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::pushDir(int64_t dstId, string localUrl, string remoteUrl)
{
    return startTask(dstId, FileTaskType::PushDir, localUrl, remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::pullDir(int64_t dstId, string remoteUrl, string localUrl)
{
    return startTask(dstId, FileTaskType::PullDir, localUrl, remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::pushDirSync(int64_t dstId, string localUrl, string remoteUrl)
{
    return startTask(dstId, FileTaskType::PushDirSync, localUrl, remoteUrl);
}

// 形参顺序与头文件一致(remoteUrl在前): 调用方按"远在前、本在后"传参。
// startTask 的签名是(localUrl, remoteUrl), 这里必须换回对应位置, 否则远端路径
// 会被当成 local_path, JZDir(...).exists() 在本地必然失败 → 返回空 task。
JZNetFileTaskPtr JZNetFileTrans::pullDirSync(int64_t dstId, string remoteUrl, string localUrl)
{
    return startTask(dstId, FileTaskType::PullDirSync, localUrl, remoteUrl);
}

JZNetFileTaskPtr JZNetFileTrans::listDir(int64_t dstId, string remoteUrl)
{
    return startTask(dstId, FileTaskType::ListDir, string(), remoteUrl);
}

bool JZNetFileTrans::waitTask(JZNetFileTaskPtr task)
{
    if (!task)
        return false;

    JZEventLoop event_loop;        
    task->recvTime = JZPlatform::getTickCountMs();
    while(task->status == JZNetFileTask::Running)
    {
        event_loop.processEvents();        
        
        int64_t cur_ms = JZPlatform::getTickCountMs();
        if (cur_ms - task->recvTime > 5 * 1000) //5秒无数据超时
        {
            LOG_W("FileTrans recv time out");
            taskFinish(task->taskId, JZNetFileTask::Error);
            break;
        }
    }

    return task->status == JZNetFileTask::Finish;
}

void JZNetFileTrans::sendPack(uint64_t net_id, const JZNetPack* pack)
{
    // 统一按 dstId 查路由表转发, 无路由则丢弃(不做单连接兼容回落)。
    auto *base = static_cast<const JZNetPackFileBase*>(pack);
    forwardPack(base, pack, 0);
}

void JZNetFileTrans::taskFinish(int task_id, JZNetFileTask::Status status, bool send_resp)
{
    if (!map_contains(m_tasks, task_id))
        return;

    LOG_FMT_I("FileTrans task = %d end, status = %d", task_id, status);    
    auto task = m_tasks[task_id];
    if (send_resp && task->remoteTaskId != -1)
    {
        JZNetPackFileResult result;
        result.srcId = m_store->localId;
        result.dstId = task->peerId;
        result.remoteTaskId = task->remoteTaskId;
        result.isFinish = (status == JZNetFileTask::Finish);
        result.error = task->error;   // 数据阶段失败原因(如打不开文件)一并带回去
        sendPack(task->netId, &result);
    }
        
    task->status = status;
    task->file.close();

    // 先取出 ListDir 结果(信号槽里 m_tasks 可能已被移除), 再移除任务
    const std::vector<std::string> listResult = task->fileList;
    map_remove(m_tasks, task_id);

    // 完成信号: 异步收尾的调用方靠它(不要用 waitTask 阻塞)。
    // 先移除再发 —— 信号槽里可能再次 startTask, 不能占着 m_tasks 的位。
    JZNetFileTaskResult result;
    result.taskId = task_id;
    result.ok = (status == JZNetFileTask::Finish);
    result.error = task->error;
    result.fileList = listResult;
    sigTaskFinished.emit(result);
}

int JZNetFileTrans::getLocalTaskId(const JZNetPack* pack)
{
    int type = pack->packetType();
    if (type == NetPack_fileTransRes)
    {
        auto res = static_cast<const JZNetPackFileOperatorRes*>(pack);
        return res->remoteTaskId;
    }
    else if (type == NetPack_fileDataReq)
    {
        auto req = static_cast<const JZNetPackFileReq*>(pack);
        return req->remoteTaskId;
    }
    else if (type == NetPack_fileDataRes)
    {
        auto res = static_cast<const JZNetPackFileRes*>(pack);
        return res->remoteTaskId;
    }
    else if (type == NetPack_fileResult)
    {
        auto res = static_cast<const JZNetPackFileResult*>(pack);
        return res->remoteTaskId;
    }
    else
    {
        JZ_UNREACHABLE();
    }
}

void JZNetFileTrans::sendFileReq(JZNetFileTask* task)
{
    // fileList 与 fileMd5List 必须同长: 下面按 fileIndex 同时下标两个 vector,
    // 长度不一致(某条分支只填了一个)会直接越界读。
    if (task->fileMd5List.size() != task->fileList.size())
    {
        LOG_FMT_W("FileTrans task %d list mismatch: fileList=%u fileMd5List=%u",
                  task->taskId, (unsigned)task->fileList.size(),
                  (unsigned)task->fileMd5List.size());
        task->error = "文件清单与 md5 清单长度不一致";
        taskFinish(task->taskId, JZNetFileTask::Error);
        return;
    }

    if (task->offset == task->fileSize)
    {
        task->fileIndex++;
        task->offset = 0;
        task->fileSize = -1;
        task->file.close();
    }        
    
    if (task->offset == 0)
    {
        assert(!task->file.isOpen());
        while (task->fileIndex < (int)task->fileList.size())
        {            
            if (task->fileMd5List[task->fileIndex] == "pass")
            {
            }
            else if(task->fileMd5List[task->fileIndex] == "dir")
            {
                string itemError;
                string full_path = resolvePath(task->fileList[task->fileIndex], PathWrite, itemError);
                if (full_path.empty())
                {
                    LOG_FMT_W("FileTrans mkdir denied: %s (%s)",
                              task->fileList[task->fileIndex].c_str(), itemError.c_str());
                    taskFinish(task->taskId, JZNetFileTask::Error);
                    return;
                }

                JZDir dir;
                if(!dir.mkpath(full_path))   // 递归建目录(父目录可能还没建)
                {
                    LOG_FMT_I("FileTrans mkdir %s failed", full_path.c_str());
                    taskFinish(task->taskId, JZNetFileTask::Error);
                    return;
                }
            }
            else
            {
                break;
            }
            task->fileIndex++;
        }
        if (task->fileIndex == (int)task->fileList.size())
        {
            taskFinish(task->taskId, JZNetFileTask::Finish);
            return;
        }

        string path = task->fileList[task->fileIndex];
        string itemError;
        path = resolvePath(path, PathWrite, itemError);
        if (path.empty())
        {
            LOG_FMT_W("FileTrans write denied: %s (%s)", task->fileList[task->fileIndex].c_str(), itemError.c_str());
            taskFinish(task->taskId, JZNetFileTask::Error);
            return;
        }
        // 单文件接收: 先确保父目录存在(群空间目录可能还没建)
        JZFileInfo fi(path);
        const string dir = fi.path();
        if (!dir.empty())
        {
            JZDir d;
            if (!d.exists(dir))
                d.mkpath(dir);
        }
        if (!task->file.open(path, "wb"))
        {
            LOG_FMT_I("FileTrans open %s failed", path.c_str());
            taskFinish(task->taskId, JZNetFileTask::Error);
            return;
        }
    }

    JZNetPackFileReq req;
    req.srcId = m_store->localId;
    req.dstId = task->peerId;
    req.offset = task->offset;
    req.taskId = task->taskId;
    req.remoteTaskId = task->remoteTaskId;    
    req.fileIndex = task->fileIndex;
    sendPack(task->netId, &req);    
}