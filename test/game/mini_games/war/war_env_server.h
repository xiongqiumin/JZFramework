#ifndef WAR_ENV_SERVER_H_
#define WAR_ENV_SERVER_H_

#include "JZCore/JZObject.h"
#include "JZCore/JZObjectPointer.h"
#include "JZCore/JZThread.h"
#include "JZJson/JZJson.h"
#include "war_scene.h"   // WarEnvEvent 定义在此 (事件目标是 WarScene)

#include <functional>
#include <string>

class JZWebSocket;
class JZWebSocketServer;

// 网络层: NetWorker(网络线程) 解析 WebSocket 消息 → postEvent 给 WarScene;
// 回包/状态构建也在这里。回合逻辑与事件处理都在 WarScene (见 WarScene::customEvent)。
class WarEnvServer : public JZObject
{
    JZ_OBJECT_DECLARE(WarEnvServer)

public:
    explicit WarEnvServer(WarScene* scene, JZObject* parent = nullptr);
    ~WarEnvServer();

    bool start(int port);

    void setClientConnected(bool connected);
    void cancelClient();
    bool hasClient() const { return m_hasClient; }

    // 网络线程: 同步投递命令给 WarScene, 返回游戏线程生成的回包
    Json::Value postStart(unsigned int seed, int seq);
    Json::Value postPolicy(const Json::Value& actions, int seq);
    Json::Value postReset(unsigned int seed, int seq);
    Json::Value postState(int seq);
    Json::Value postEnd();

    // 游戏线程: 处理命令并生成回包 (customEvent 调用, 结果写入 event.result)
    Json::Value handleCommand(const WarEnvEvent& e);
    void sendReply(const Json::Value& v);
    void resetEvents();

protected:
    class NetWorker;
    Json::Value buildState(const char* cmd, int seq) const;
    void applyAction(const Json::Value& action, Json::Value& errors);
    // 单位级动作必须显式带 unit 或 units; recruit 是唯一的城堡级动作。
    void forEachUnit(const Json::Value& action, Json::Value& errors,
                     const std::function<void(WarUnit*)>& fn);

private:
    Json::Value postEvent(WarEnvEvent::Kind kind, int seq, unsigned int seed = 0,
                          const Json::Value& data = Json::Value());

    WarScene* m_scene = nullptr;
    JZThread* m_netThread = nullptr;
    NetWorker* m_worker = nullptr;

    bool m_stopping = false;
    bool m_hasClient = false;

    mutable Json::Value m_cachedTerrain;      // 地形只在 reset 时重建
    mutable unsigned int m_cachedTerrainSeed = 0;
};

#endif // WAR_ENV_SERVER_H_
