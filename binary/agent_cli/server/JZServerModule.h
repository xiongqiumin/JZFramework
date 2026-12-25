// JZServerModule —— server 子模块的公共基类
//
// 每个子模块(Auth / Task / Agent / Fs / Stream / Site / Chat)都是 JZObject 子类:
//   · JZObject 给了 connect() 与 guardPointer() —— 挂接 cliLink 信号、
//     在 lambda 里守住"对象可能已经析构"都要用它;
//   · 所有权: 由 JZAgentHttpServer(门面)构造时 new, 析构时一起回收。
//
// 模块之间怎么互相访问: **从门面拿对方指针**。
//   门面 JZAgentHttpServer 持有全部子模块并暴露访问器(auth()/task()/chat()/...),
//   所以 TaskService 里写 m_srv->chat()->chatFinishRun(taskId) 就够了。
//   为什么不互相持有、也不用回调表: 依赖关系全部集中在门面的构造处(一眼看完),
//   模块头文件里只前向声明门面, 不 include 它 —— 没有环。
#ifndef JZ_SERVER_MODULE_H_
#define JZ_SERVER_MODULE_H_

#include "JZObject.h"
#include "JZServerContext.h"

class JZAgentHttpServer;

class JZServerModule : public JZObject
{
public:
    JZServerModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent = nullptr)
        : JZObject(parent), m_ctx(ctx), m_srv(srv)
    {
    }

    JZServerContext *ctx() const { return m_ctx; }
    JZAgentHttpServer *server() const { return m_srv; }

protected:
    JZServerContext *m_ctx = nullptr;
    JZAgentHttpServer *m_srv = nullptr;
};

#endif // JZ_SERVER_MODULE_H_