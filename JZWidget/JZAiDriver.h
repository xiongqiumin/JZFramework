#ifndef JZ_AI_DRIVER_H_
#define JZ_AI_DRIVER_H_
#include "JZWidget.h"
#include "JZImage.h"

class JZWindow;
class JZEvent;

// 每个 JZWindow 挂一个 JZAiDriver (由窗口持有, 懒建)。无状态门面: 不建覆盖层、
// 不做动画、不改输入。AI / 自动化 / MCP 通过它统一取三样东西:
//   ① 控件树与每个控件的 AI 操作 (semanticTree/widgetInfo/resolve/actions);
//   ② 本窗口当前帧 (grab/render/savePng);
//   ③ 任意 JZEvent 的事件投递 (postEvent/sendEvent)。
//
// ⚠ 取帧与控件树读取须在窗口所属线程调用 (后端抓帧/控件树有线程亲和);
//   postEvent 任意线程可调, sendEvent 宜在窗口线程 (跨线程会阻塞等待)。
class JZFRAMEWORK_API JZAiDriver : public JZObject
{
    JZ_OBJECT_DECLARE(JZAiDriver)

public:
    explicit JZAiDriver(JZWindow* window, JZObject* parent = nullptr);
    JZWindow* window() const { return m_window; }

    // ---- 控件树 / AI 能力 (只读) ----
    // 无障碍语义树, 等价于窗口的 dumpSemanticTree; maxDepth<0 不限深。
    Json::Value semanticTree(int maxDepth = -1) const;
    // 单个控件节点 (不含子树), 供 MCP 取 viewId/text/role/bounds/actions。
    Json::Value widgetInfo(JZWidget* w) const;
    // "#viewId" 按对象名精确匹配; 其余按 aiRole(role) 不区分大小写匹配。
    // 深度优先, 取第一个可见命中 (根节点自身也参与); 不跨子窗口。
    JZWidget* resolve(const std::string& selector) const;
    // 该控件声明支持的 AI 动作 (click/setValue/setText/select/toggle ...)。
    std::vector<JZAiAction> actions(JZWidget* w) const;
    bool supports(JZWidget* w, const std::string& action) const;
    // [{name, params}, ...], 直接给 MCP 回包用。
    Json::Value actionsJson(JZWidget* w) const;

    // ---- 取帧 ----
    JZImage grab() const;                  // 最近一次上屏帧 (JZWidget::grab)
    JZImage render(float scale = 0) const; // 当场重绘帧 (scale<=0 跟随窗口 DPI)
    bool savePng(const std::string& path, bool forceRender = false) const;

    // ---- 事件注入 ----
    // post: 异步, 接管 event 所有权; 走 JZApplication::postEvent(m_window, ev),
    //       窗口线程按类型路由 (mouse 命中测试 / key 焦点链 / close / 自定义事件)。
    void postEvent(JZEvent* ev);
    // send: 同步, 不接管所有权, 返回 ev->isAccepted()。
    bool sendEvent(JZEvent* ev);
    // 直接投给窗口内指定对象 (绕过窗口级路由; 调用方自己填好 localPos 等字段)。
    void postEvent(JZObject* target, JZEvent* ev);
    bool sendEvent(JZObject* target, JZEvent* ev);

private:
    JZWindow* m_window;   // 拥有者; 本对象是它的子对象, 生命周期由窗口保证
};

#endif // JZ_AI_DRIVER_H_
