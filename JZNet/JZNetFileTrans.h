#ifndef JZNET_FILE_TRANS_H_
#define JZNET_FILE_TRANS_H_
#include <functional>
#include "JZObject.h"
#include "JZNetPacket.h"
#include "JZNetClient.h"
#include "JZNetServer.h"

enum FileTaskType {
    None,
    Hello,   // 路由握手: 连上后交换本端全局 id, 双方登记 id -> 这条连接(无 task, 不应答)
    Push,    //发送数据， 我发push 或对方 pull
    Pull,    //接收数据，     
    PushDir,
    PullDir,
    PushDirSync,
    PullDirSync,
    CheckMd5,
    MkDir,
    RmDir,
    RmFile,
    ListDir,     // 列远端目录(回包 fileList, 不传内容)
};

// 5 个文件包共用的路由头: srcId=发起端点, dstId=目标端点(均为 endpoints 表分配的全局 id)。
// 中间节点按 dstId 查本地路由表转发, 不解释内层 task 语义。
class JZFRAMEWORK_API JZNetPackFileBase : public JZNetPack
{
public:
    int64_t srcId = 0;
    int64_t dstId = 0;
protected:
    void saveRoute(JZDataStream &s) const { s << srcId << dstId; }
    void loadRoute(JZDataStream &s) { s >> srcId >> dstId; }
};

//JZNetPackFileOperatorf
class JZFRAMEWORK_API JZNetPackFileOperatorReq : public JZNetPackFileBase
{
public:
	JZNetPackFileOperatorReq();
	virtual ~JZNetPackFileOperatorReq();

	virtual int packetType() const;
	virtual void saveToStream(JZDataStream& s) const;
	virtual void loadFromStream(JZDataStream& s);

    int32_t method;
	int32_t taskId;

    std::string remoteUrl;
    std::vector<std::string> fileList;   //remote
    std::vector<std::string> fileMd5List;
    // Hello 广播用: 本端已知的全部路由 id(含 m_id), 供对端合并出全局路由表
    std::vector<int64_t> routeIds;
};

//JZNetPackFileOperator
class JZFRAMEWORK_API JZNetPackFileOperatorRes : public JZNetPackFileBase
{
public:
    JZNetPackFileOperatorRes();
    virtual ~JZNetPackFileOperatorRes();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream& s) const;
    virtual void loadFromStream(JZDataStream& s);

    bool ok;
	int32_t taskId;          //本地id
	int32_t remoteTaskId;    //远端id        
    std::vector<std::string> fileList;
    std::vector<std::string> fileMd5List;

    std::string error;
};

//JZNetPackFileReq 总是先发请求数据，再发接收
class JZFRAMEWORK_API JZNetPackFileReq : public JZNetPackFileBase
{
public:
	JZNetPackFileReq();
	virtual ~JZNetPackFileReq();

	virtual int packetType() const;
	virtual void saveToStream(JZDataStream& s) const;
	virtual void loadFromStream(JZDataStream& s);
        
    int32_t taskId;
	int32_t remoteTaskId;
	int64_t offset;
    int32_t fileIndex;
};

//JZNetPackFileRes
class JZFRAMEWORK_API JZNetPackFileRes : public JZNetPackFileBase
{
public:
	JZNetPackFileRes();
	virtual ~JZNetPackFileRes();

	virtual int packetType() const;
	virtual void saveToStream(JZDataStream& s) const;
	virtual void loadFromStream(JZDataStream& s);
	    
    int32_t taskId;
	int32_t remoteTaskId;
    int32_t fileIndex;
    int64_t fileSize;
	JZByteArray buffer;
};

//JZNetPackFileResult
class JZFRAMEWORK_API JZNetPackFileResult : public JZNetPackFileBase
{
public:
    JZNetPackFileResult();
    virtual ~JZNetPackFileResult();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream& s) const;
    virtual void loadFromStream(JZDataStream& s);
    
    int32_t remoteTaskId;
    bool isFinish;
    std::string error;   // 失败原因(数据阶段对端读/写失败), 成功时为空
};

class JZFRAMEWORK_API JZNetFileTask
{
public:    
    enum Status {
        Running,
        Error,
        Finish,
    };

    JZNetFileTask();

    FileTaskType type;
    uint64_t netId;          // 原直连连接句柄(server 侧=conn; client 侧=0), 断链收口用
    int64_t peerId = 0;      // 端到端对端端点 id(endpoints 表分配), 发包路由用
	int32_t taskId;
	int32_t remoteTaskId;
    Status status;

	JZFile file;	
	int64_t fileSize;
	int64_t offset;    
    int64_t recvTime;

    int32_t fileIndex;
    std::vector<std::string> fileList;
    std::vector<std::string> fileMd5List;
    std::string error;   // 失败原因(对端拒绝 / 连接中断), 成功时为空
};
typedef std::shared_ptr<JZNetFileTask> JZNetFileTaskPtr;

// 任务完成回执: 一个参数把结果带全, 免得信号参数越加越多。
struct JZFRAMEWORK_API JZNetFileTaskResult
{
    int32_t taskId = 0;
    bool ok = false;
    std::string error;                 // 失败原因(连接中断/对端拒绝), 成功时为空
    std::vector<std::string> fileList; // list_dir 的结果, 其它操作为空
};

/*
先发送 JZNetPackFileOperatorReq 建立通道，通道建立后，总是由数据发送方发送 JZNetPackFileReq
*/
class JZFRAMEWORK_API JZNetFileTrans : public JZObject
{

public:
    static bool isFilePack(int type);
    static void registPack();

    // parent: 信号接收者的父对象(可空)。任务结束/失败都会发 sigTaskFinished,
    // 调用方用信号收尾, **不要用 waitTask 阻塞**。
	explicit JZNetFileTrans(JZObject *parent = nullptr);
	~JZNetFileTrans() override;

    // 路径策略: 服务端角色(setServer 后)必须显式配置, 没配就拒绝所有路径(不做 rootDir 兼容回落)。
    // 客户端角色只解析自己的本地路径(fullPath, 通常 m_path 为空 = 原样), 远端由服务端按策略判。
    // access 是 PathAccess 位组合; 回调返回 false 或空 resolved 都算拒绝。
    enum PathAccess { PathRead = 1, PathWrite = 2, PathDelete = 4 };
    using PathPolicy = std::function<bool(const std::string &path, int access,
                                          std::string &resolved, std::string &error)>;
    void setPathPolicy(PathPolicy policy);

    // 本端全局端点 id(endpoints 表分配; server 群空间用 kSpaceEndpointId) + 承载传输的连接对象。
    // 取代 setClient/setServer: id 用来判"包是不是给我的", 重载区分 client/server 省去 dynamic_cast。
    void setId(int64_t id, JZNetClient *client);
    void setId(int64_t id, JZNetServer *server);
    int64_t id() const { return m_store->localId; }

    // 一个逻辑端点(进程里可能同时有 server 群空间 + inproc cli)持有一份共享路由表,
    // 该端点的多条连接(hub + 各 nodeLink)共享它; 收到 dstId 非本端的包时按表转发, 不建本地 task。
    struct Route
    {
        Route() = default;
        Route(JZNetObject *n, uint64_t c) : node(n), conn(c) {}
        JZNetObject *node = nullptr;
        uint64_t conn = 0;
    };
    struct RouteStore {
        int64_t localId = 0;                 // 本端全局端点 id
        std::map<int64_t, Route> routes;     // dstId -> 下一跳连接
    };
    void setRouteStore(const std::shared_ptr<RouteStore> &store);
    std::shared_ptr<RouteStore> routeStore() const { return m_store; }
    // 本端点设本地全局 id(cli 从 helloAck 拿到后调一次), 并重播 Hello
    void setLocalId(int64_t id);
    void addRoute(int64_t dstId, JZNetObject *node, uint64_t conn = 0);
    void removeRoutesOfConn(uint64_t conn);  // 按连接句柄清本端点路由(断链时)
    static const int64_t kSpaceEndpointId = -1;

    // startTask 返回空时的原因(本地文件不存在 / 目录不存在 / md5 算不出等)。
    // 调用方拿不到 task 就只剩"启动失败"一句, 排查时看不出是哪一条, 故留这个原因串。
    // ⚠ 只在最近一次 startTask 返回后有效; 下次调用即被清掉。
    std::string lastError() const { return m_lastError; }

	void setRootDir(std::string path);
    std::string rootDir() const;

    std::string fullPath(std::string path);
    
    // 以下任务接口首参 dstId = 目标端点的全局 id(endpoints 表分配), 不是连接句柄。
    JZNetFileTaskPtr checkMd5(int64_t dstId, std::string localUrl, std::string remoteUrl);
    
    JZNetFileTaskPtr mkdir(int64_t dstId, std::string remoteUrl);
    JZNetFileTaskPtr rmdir(int64_t dstId, std::string remoteUrl);
    JZNetFileTaskPtr rmfile(int64_t dstId, std::string remoteUrl);
	JZNetFileTaskPtr pushFile(int64_t dstId, std::string localUrl, std::string remoteUrl);
	JZNetFileTaskPtr pullFile(int64_t dstId, std::string remoteUrl, std::string localUrl);   
    JZNetFileTaskPtr pushDir(int64_t dstId, std::string localUrl, std::string remoteUrl);
    JZNetFileTaskPtr pullDir(int64_t dstId, std::string remoteUrl, std::string localUrl);    
    JZNetFileTaskPtr pushDirSync(int64_t dstId, std::string localUrl, std::string remoteUrl); //同步，删除远端多余的文件
    JZNetFileTaskPtr pullDirSync(int64_t dstId, std::string remoteUrl, std::string localUrl);
    // 列远端目录: 结果在 task->fileList(相对路径, 目录带尾'/')。task->fileMd5List 不填。
    JZNetFileTaskPtr listDir(int64_t dstId, std::string remoteUrl);
    
    // ⚠ 阻塞接口(仅调试/测试用): 会原地转事件循环等任务结束, 5s 无数据即失败。
    //   正式链路请连 sigTaskFinished 异步收尾, 不要在事件循环/工具调用里用它。
    bool waitTask(JZNetFileTaskPtr task);
    void closeConn(uint64_t net_id);
	bool recvPack(uint64_t net_id,JZNetPackPtr pack);    

jz_signals:
    // 任务结束(成功/失败/连接关闭), 结果用一个 JZNetFileTaskResult 带全。
    // taskId 是发起方拿到的 task->taskId; ok=false 时 error 给出失败原因
    // (连接中断 / 对端拒绝原文), fileList 只有 list_dir 有值。
    JZSignal<const JZNetFileTaskResult &> sigTaskFinished;

protected:
    std::string resolvePath(const std::string &path, int access, std::string &error);
    std::string fileKey(const std::string &filepath);
    int getLocalTaskId(const JZNetPack* pack);
	void sendPack(uint64_t net_id, const JZNetPack* pack);
    // 按 pack 的 dstId 路由: 命中本端 dealPack, 否则查路由表转发(不建 task)
    void routePack(JZNetPackPtr pack, uint64_t net_id);
    void forwardPack(const JZNetPackFileBase *base, const JZNetPack *pack, uint64_t fromConn);
    void sendFileReq(JZNetFileTask* task);

    void dealPack(uint64_t net_id, JZNetPackPtr pack);
    void dealHello(uint64_t net_id, JZNetPackFileOperatorReq *req);
    void dealOpReq(uint64_t net_id, JZNetPackFileOperatorReq *req);
    void dealOpRes(uint64_t net_id, JZNetPackFileOperatorRes *res);
    // 连上后发 Hello(method=Hello, srcId=本端id, routeIds=本表全部路由) 广播给对端
    void sayHello(const Route &to);
    // 本端 id 变更(helloAck 下发)后, 向所有已知连接重播一次 Hello
    void resayHello();

	JZNetFileTaskPtr startTask(int64_t dstId, FileTaskType req_type,std::string localUrl, std::string remoteUrl);
    void taskFinish(int task_id, JZNetFileTask::Status status, bool send_error = true);
    bool getFileList(std::string dir,std::vector<std::string> &fileList, std::vector<std::string> &fileMd5List,bool calcMd5);
    bool getTaskFileList(JZNetFileTask *task, std::string dir, std::string remote_dir, std::vector<std::string> &remoteFileList, bool calcMd5);

    std::map<int,JZNetFileTaskPtr> m_tasks;
	JZNetServer* m_server;
	JZNetClient* m_client;
	std::string m_path;
	PathPolicy m_pathPolicy;
	int m_taskId;
    int64_t m_eachRoundSize = 128 * 1024;   // 单个文件数据包的最大载荷(与 JZFile::read 同为 int64_t)
    std::string m_lastError;                // startTask 返回空时的原因, 见 lastError()

    std::shared_ptr<RouteStore> m_store;   // 本逻辑端点共享的路由表 + 本地 id
};

#endif
