#include "JZComboBox.h"
#include "JZWindow.h"
#include "JZListWidget.h"
#include "JZPainter.h"
#include "JZStylePainter.h"
#include "JZFontMetrics.h"
#include "JZScreen.h"
#include <algorithm>
#include <cstdio>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// 本文件不用任何 Win32 API(尺寸/弹出窗都由框架自己算), 之前顺带引了 windows.h;
// 现在去掉, 好让 wasm 分支也能直接编(emcc 没有 windows.h)。

namespace {
// 弹层是独立窗口, 不吃 owner 的 paintEvent: 把 ::part 解析出来的颜色转成 inline style 落上去。
std::string cssColor(const JZOptional<JZColor>& c)
{
    if (!c.isSome())
        return {};
    const JZColor v = c.value();
    char buf[16];
    snprintf(buf, sizeof(buf), "#%02X%02X%02X", v.red(), v.green(), v.blue());
    return buf;
}
} // namespace

JZ_OBJECT_IMPL(JZComboBox, JZWidget)

JZComboBox::JZComboBox(JZWidget* parent)
    : JZWidget(parent)
    , currentIndexChanged(this)
    , currentTextChanged(this)
{}

void JZComboBox::addItem(const std::string& text)
{
    m_items.push_back(text);
    if (m_current < 0) m_current = 0;
}

void JZComboBox::addItems(const std::vector<std::string>& texts)
{
    for (auto& t : texts) m_items.push_back(t);
    if (m_current < 0 && !m_items.empty()) m_current = 0;
}

void JZComboBox::insertItem(int index, const std::string& text)
{
    if (index < 0 || index > (int)m_items.size()) index = (int)m_items.size();
    m_items.insert(m_items.begin() + index, text);
    if (m_current < 0) m_current = 0;
}

void JZComboBox::removeItem(int index)
{
    if (index < 0 || index >= (int)m_items.size()) return;
    m_items.erase(m_items.begin() + index);
    if (m_current >= (int)m_items.size()) m_current = (int)m_items.size() - 1;
}

void JZComboBox::clear()
{
    m_items.clear();
    m_current = -1;
}

int JZComboBox::currentIndex() const
{ return m_current; }

void JZComboBox::setCurrentIndex(int index)
{
    if (index >= 0 && index < (int)m_items.size())
        m_current = index;
}

std::string JZComboBox::currentText() const
{
    if (m_current >= 0 && m_current < (int)m_items.size())
        return m_items[m_current];
    return {};
}

void JZComboBox::setCurrentText(const std::string& text)
{
    for (int i = 0; i < (int)m_items.size(); ++i) {
        if (m_items[i] == text) { m_current = i; break; }
    }
}

std::string JZComboBox::itemText(int index) const
{
    if (index >= 0 && index < (int)m_items.size())
        return m_items[index];
    return {};
}

int JZComboBox::count() const
{ return (int)m_items.size(); }

JZSize JZComboBox::sizeHint() const
{
    int w = m_width > 0 ? m_width : 120;
    return JZSize(w, 28);
}

JZSize JZComboBox::minimumSizeHint() const
{
    // 下拉框: 宽度保留文本 + 下拉按钮最小占位, 高度保留一行下限。
    return JZSize(60, 26);
}

// ==================== 样式 ====================
JZStyleSet JZComboBox::uaStyle() const
{
    // 与改造前硬编码一致: 白底 / #808080 1px 边框 / 3px 圆角 / #202020 字
    JZStyleSet s;
    s.background = JZOptional<JZColor>::Some(JZColor(0xFF, 0xFF, 0xFF));
    s.setBorder(JZColor(0x80, 0x80, 0x80), 1);
    s.radius = 3;
    s.color = JZOptional<JZColor>::Some(JZColor(0x20, 0x20, 0x20));
    return s;
}

JZStyleSet JZComboBox::uaStyleFor(const std::string& part) const
{
    JZStyleSet s;
    if (part == "arrow") {
        s.color = JZOptional<JZColor>::Some(JZColor(0x55, 0x55, 0x55));   // 箭头色
    } else if (part == "popup") {
        // 默认与 JZWindow 一致 (浅灰底, 无边框), 避免改变弹层外观
        s.background = JZOptional<JZColor>::Some(JZColor(0xF0, 0xF0, 0xF0));
    } else if (part == "option") {
        s.background = JZOptional<JZColor>::Some(JZColor(0xFF, 0xFF, 0xFF));
        s.color = JZOptional<JZColor>::Some(JZColor(0x20, 0x20, 0x20));
    }
    return s;
}

std::vector<std::string> JZComboBox::styleProps() const
{
    std::vector<std::string> v = JZWidget::styleProps();
    v.push_back("color");   // 文本颜色
    return v;
}

void JZComboBox::paintEvent(JZPainterEvent* event)
{
    JZPainter p(this);
    int w = width(), h = height();

    // 盒子层 (背景/边框/圆角) 由样式驱动; 内容几何保持原坐标, 避免 1px 位移
    JZStyleSet s = style();
    JZStylePainter::drawBox(p, s, rect());

    JZFont font = JZStylePainter::font(s, 14);
    p.setFont(font);
    p.setPen(JZPen(s.color.valueOr(JZColor(0x20, 0x20, 0x20)), 1));
    if (m_current >= 0 && m_current < (int)m_items.size())
        p.drawText(4, JZFontMetrics::centerY(font, h), m_items[m_current].c_str());

    // 下拉箭头 (颜色走 ::part(arrow))
    JZStyleSet arrow = styleFor("arrow");
    int ax = w - 16, ay = h / 2;
    p.setPen(JZPen(arrow.color.valueOr(JZColor(0x55, 0x55, 0x55)), 1));
    p.drawLine(ax, ay - 3, ax + 6, ay + 3);
    p.drawLine(ax + 6, ay + 3, ax + 12, ay - 3);
}

// ==================== 下拉弹层 ====================
// 弹层 = JZWindow(Popup) + JZListWidget: 点击项/Enter 收编并关闭,
// Esc/外部点击关闭 (Popup 抓取 + JZWindow::keyPressEvent)。
// 注意弹层开着时, 对 combo 自身的点击被弹层抓取吞掉, 不会"关闭又重开"。

void JZComboBox::ensurePopup()
{
    if (m_popup)
        return;

    m_popup = new JZWindow(this);
    m_popup->setWindowType(JZWindow::Popup);
    m_popupList = new JZListWidget(m_popup);

    // 激活 (点击项 / Enter): 收编选择并关闭弹层
    connect(&m_popupList->sigActivated, [this](int idx) {
        if (idx >= 0 && idx < (int)m_items.size() && idx != m_current) {
            setCurrentIndex(idx);
            update();
            currentIndexChanged.emit(m_current);
            currentTextChanged.emit(currentText());
        }
        hidePopup();
    });
}

bool JZComboBox::isPopupOpen() const
{
    return m_popup && m_popup->isVisible();
}

void JZComboBox::showPopup()
{
    if (isPopupOpen() || m_items.empty())
        return;
    ensurePopup();
    setStyleState(JZWidget::Pressed, true);   // 展开态, 供 :active/:pressed 命中

    // ::part(popup/option) 落到独立弹层: popup 用 inline style, option 背景走列表专用接口
    JZStyleSet pop = styleFor("popup");
    std::string css;
    if (pop.background.isSome() && pop.background.value().alpha() > 0)
        css += "background-color:" + cssColor(pop.background) + ";";
    if (pop.borderColor.isSome() && pop.borderColor.value().alpha() > 0)
        css += "border:1px solid " + cssColor(pop.borderColor) + ";";
    if (!css.empty())
        m_popup->setStyle(css);
    JZStyleSet opt = styleFor("option");
    if (opt.background.isSome() && opt.background.value().alpha() > 0)
        m_popupList->setBackgroundColor(opt.background.value());

    // 同步条目与当前选中 (允许 open 后 combo 条目有变化)
    m_popupList->clear();
    m_popupList->appendItems(m_items);
    m_popupList->setCurrentIndex(std::max(0, m_current));

    // 尺寸: 宽同 combo, 高 = 可见项数 * 行高 + 边距 (超出 8 项滚屏)
    // 内部列表必须显式铺满弹窗 (JZMenu::popup 同款范式): 子控件无"自动铺满"
    // 机制, 不设几何列表保持默认 0×0, 下拉会开出空白矩形。
    const int maxVisible = 8;
    int h = std::min((int)m_items.size(), maxVisible) * m_popupList->itemHeight() + 4;
    m_popupList->setGeometry(0, 0, width(), h);
    m_popup->resize(width(), h);

    // 位置: combo 左下角; 屏幕下方放不下则向上翻。
    // 屏幕高度走 JZScreen 的平台实现(Windows = 显示器, 浏览器 = 页面指定的屏幕区域),
    // 不再直接问 GetSystemMetrics —— 后者在没 windows.h 的平台编不过。
    JZPoint below = mapToGlobal(JZPoint(0, height()));
    JZPoint above = mapToGlobal(JZPoint(0, 0)) - JZPoint(0, h);
    const int screenH = JZScreen::primaryScreen().availableGeometry().height();
    JZPoint pos = (below.y() + h <= screenH) ? below : above;

    // 先定位再显示: moveScreen 惰性记录, createWindow 时作为初始位置
    // (ShowWindow 前就位, 无闪烁)
    m_popup->moveScreen(pos.x(), pos.y());
    m_popup->show();            // 惰性创建 (外部按下由消息泵统一判定, 见 filterPopupPress)
    m_popupList->setFocus();    // 键盘导航交给列表
    m_popup->execModal(false);  // 不禁用 owner; 外点由消息泵关闭弹层并吞掉
}

void JZComboBox::hidePopup()
{
    if (isPopupOpen())
        m_popup->hide();        // -> execModal 退出
    setStyleState(JZWidget::Pressed, false);
}

// ==================== 鼠标 / 滚轮 ====================

void JZComboBox::mousePressEvent(JZMouseEvent* event)
{
    if (event->button() == JZMouseEvent::LeftButton)
        showPopup();   // 弹层开着时外部点击会被消息泵吞掉并关闭, 不会进到这里
}

void JZComboBox::wheelEvent(JZMouseEvent* event)
{
    if ((int)m_items.size() > 0) {
        selectNext(event->wheelDelta() > 0 ? -1 : 1);
        event->accept();   // 已消费, 不向父链冒泡
    } else {
        JZWidget::wheelEvent(event);
    }
}

void JZComboBox::selectNext(int dir)
{
    int n = (int)m_items.size();
    if (n == 0)
        return;
    int idx = ((currentIndex() + dir) % n + n) % n;
    if (idx == m_current)
        return;
    setCurrentIndex(idx);
    update();
    currentIndexChanged.emit(m_current);
    currentTextChanged.emit(currentText());
}
