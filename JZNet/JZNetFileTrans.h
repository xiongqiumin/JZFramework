#ifndef JZNET_FILE_TRANS_H_
#define JZNET_FILE_TRANS_H_
#include <functional>
#include "JZObject.h"
#include "JZNetPacket.h"
#include "JZNetClient.h"
#include "JZNetServer.h"

enum FileTaskType {
    None,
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

//JZNetPackFileOperatorf
class JZFRAMEWORK_API JZNetPackFileOperatorReq : public JZNetPack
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
};

//JZNetPackFileOperator
class JZFRAMEWORK_API JZNetPackFileOperatorRes : public JZNetPack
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
class JZFRAMEWORK_API JZNetPackFileReq : public JZNetPack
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
class JZFRAMEWORK_API JZNetPackFileRes : public JZNetPack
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
class JZFRAMEWORK_API JZNetPackFileResult : public JZNetPack
{
public:
    JZNetPackFileResult();
    virtual ~JZNetPackFileResult();

    virtual int packetType() const;
    virtual void saveToStream(JZDataStream& s) const;
    virtual void loadFromStream(JZDataStream& s);
    
    int32_t remoteTaskId;
    bool isFinish;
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
    uint64_t netId;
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

	void setClient(JZNetClient *client);
	void setServer(JZNetServer *server);
	void setRootDir(std::string path);
    std::string rootDir() const;

    std::string fullPath(std::string path);
    
    JZNetFileTaskPtr checkMd5(uint64_t net_id, std::string localUrl, std::string remoteUrl);
    
    JZNetFileTaskPtr mkdir(uint64_t net_id, std::string remoteUrl);
    JZNetFileTaskPtr rmdir(uint64_t net_id, std::string remoteUrl);
    JZNetFileTaskPtr rmfile(uint64_t net_id, std::string remoteUrl);
	JZNetFileTaskPtr pushFile(uint64_t net_id,std::string localUrl, std::string remoteUrl);
	JZNetFileTaskPtr pullFile(uint64_t net_id,std::string remoteUrl,std::string localUrl);   
    JZNetFileTaskPtr pushDir(uint64_t net_id, std::string localUrl, std::string remoteUrl);
    JZNetFileTaskPtr pullDir(uint64_t net_id, std::string remoteUrl, std::string localUrl);    
    JZNetFileTaskPtr pushDirSync(uint64_t net_id, std::string localUrl, std::string remoteUrl); //同步，删除远端多余的文件
    JZNetFileTaskPtr pullDirSync(uint64_t net_id, std::string remoteUrl, std::string localUrl);
    // 列远端目录: 结果在 task->fileList(相对路径, 目录带尾'/')。task->fileMd5List 不填。
    JZNetFileTaskPtr listDir(uint64_t net_id, std::string remoteUrl);
    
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
    void sendFileReq(JZNetFileTask* task);

    void dealPack(uint64_t net_id, JZNetPackPtr pack);
    void dealOpReq(uint64_t net_id, JZNetPackFileOperatorReq *req);
    void dealOpRes(uint64_t net_id, JZNetPackFileOperatorRes *res);

	JZNetFileTaskPtr startTask(uint64_t net_id, FileTaskType req_type,std::string localUrl, std::string remoteUrl);
    void taskFinish(int task_id, JZNetFileTask::Status status, bool send_error = true);
    bool getFileList(std::string dir,std::vector<std::string> &fileList, std::vector<std::string> &fileMd5List,bool calcMd5);
    bool getTaskFileList(JZNetFileTask *task, std::string dir, std::string remote_dir, std::vector<std::string> &remoteFileList, bool calcMd5);

	std::map<int,JZNetFileTaskPtr> m_tasks;
	JZNetServer* m_server;
	JZNetClient* m_client;
	std::string m_path;
	PathPolicy m_pathPolicy;
	int m_taskId;
	int m_eachRoundSize;
};

#endif
