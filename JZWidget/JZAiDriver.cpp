#include "JZAiDriver.h"
#include "JZWindow.h"
#include "JZApplication.h"

#include <cctype>

JZ_OBJECT_IMPL(JZAiDriver, JZObject)

static std::string aiLower(std::string s)
{
    for (char& c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}

JZAiDriver::JZAiDriver(JZWindow* window, JZObject* parent)
    : JZObject(parent)
    , m_window(window)
{
}

// ==================== 控件树 / AI 能力 ====================

Json::Value JZAiDriver::semanticTree(int maxDepth) const
{
    return m_window ? m_window->dumpSemanticTree(maxDepth) : Json::Value(Json::objectValue);
}

Json::Value JZAiDriver::widgetInfo(JZWidget* w) const
{
    return w ? w->dumpSemanticTree(0) : Json::Value(Json::objectValue);
}

JZWidget* JZAiDriver::resolve(const std::string& selector) const
{
    if (!m_window || selector.empty())
        return nullptr;

    const bool byName = (selector[0] == '#');
    const std::string want = byName ? selector.substr(1) : aiLower(selector);

    // 与 dumpSemanticTree 同口径: 只走可见控件, 不跨子窗口, 深度优先。
    std::vector<JZObject*> stack { m_window };
    while (!stack.empty())
    {
        JZObject* obj = stack.back();
        stack.pop_back();
        JZWidget* w = jzobject_cast<JZWidget*>(obj);
        if (!w || (!w->isVisible() && w != m_window))
            continue;

        const bool hit = byName ? (w->objectName() == want)
                                : (aiLower(w->aiRole()) == want);
        if (hit)
            return w;

        const auto& childs = w->children();
        for (auto it = childs.rbegin(); it != childs.rend(); ++it)
        {
            if (jzobject_cast<JZWindow*>(*it))   // 不跨子窗口 (与原 MCP 解析同口径)
                continue;
            stack.push_back(*it);
        }
    }
    return nullptr;
}

std::vector<JZAiAction> JZAiDriver::actions(JZWidget* w) const
{
    return w ? w->aiActions() : std::vector<JZAiAction>();
}

bool JZAiDriver::supports(JZWidget* w, const std::string& action) const
{
    for (const auto& a : actions(w))
    {
        if (a.name == action)
            return true;
    }
    return false;
}

Json::Value JZAiDriver::actionsJson(JZWidget* w) const
{
    Json::Value arr(Json::arrayValue);
    for (const auto& a : actions(w))
    {
        Json::Value o(Json::objectValue);
        o["name"] = a.name;
        if (!a.params.empty())
            o["params"] = a.params;
        arr.append(o);
    }
    return arr;
}

// ==================== 取帧 ====================

JZImage JZAiDriver::grab() const
{
    return m_window ? m_window->grab() : JZImage();
}

JZImage JZAiDriver::render(float scale) const
{
    return m_window ? m_window->render(scale) : JZImage();
}

bool JZAiDriver::savePng(const std::string& path, bool forceRender) const
{
    JZImage img = forceRender ? render() : grab();
    return !img.isNull() && img.save(path);
}

// ==================== 事件注入 ====================

void JZAiDriver::postEvent(JZEvent* ev)
{
    if (!ev)
        return;
    if (m_window && jzApp)
        jzApp->postEvent(m_window, ev);   // 所有权交给事件队列
    else
        delete ev;
}

bool JZAiDriver::sendEvent(JZEvent* ev)
{
    if (!m_window || !ev || !jzApp)
        return false;
    jzApp->sendEvent(m_window, ev);       // 所有权仍在调用方
    return ev->isAccepted();
}

void JZAiDriver::postEvent(JZObject* target, JZEvent* ev)
{
    if (!ev)
        return;
    if (target && jzApp)
        jzApp->postEvent(target, ev);
    else
        delete ev;
}

bool JZAiDriver::sendEvent(JZObject* target, JZEvent* ev)
{
    if (!target || !ev || !jzApp)
        return false;
    jzApp->sendEvent(target, ev);
    return ev->isAccepted();
}
