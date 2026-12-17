// ==================== 整条链路: computer-use -> 虚拟桌面 -> 应用 ====================
// 这里调的 **就是一份 CU 脚本会走的那批底层 API**(JZComputerUse 的静态接口 = JS 侧
// `__jz.computeruse.*` 的底层实现), 只是用 C++ 调:
//
//   截图 -> layoutTree 找控件 -> 用**物理像素坐标** click -> 读状态 -> 再截图
//
// 链路形状:
//   JZComputerUse            (**物理像素**坐标 / 语义树 / 稳定判定 —— 脚本看到的那层)
//     └─ JZVirtualDevice     (桌面坐标系 + 命中窗口 + 注入; 由 setVirtualDesktop 挂上)
//          └─ JZVirtualWindow (无原生窗口的顶层窗口, 有桌面坐标与 z 序)
//               └─ 控件        (JZCheckbox / JZLineEdit / JZLabel)
//
// 验证的重点:
//   ① 布局树就是"给脚本看的可访问树"(source=semantic, rect 是**物理像素**);
//   ② 布局树给的 rect 与 click 收的坐标**就是同一套物理像素** —— 这是"能定位就能点中"的根;
//   ③ 读状态走布局 (checked/text), 不碰像素;
//   ④ 命中按 z 序, focusWindow 能切目标;
//   ⑤ 虚拟模式下"进程/窗口管理"走**同一套语义**(落在 JZVirtualDevice 上, 不碰真实系统):
//      切前台(focusWindow/focusProcess)·停进程(terminateProcess(名字))·窗口表/摆位(windows/windowState)
//      都真能干活; 而 startProcess / launch 这里**明确失败**, 因为本用例没有注入"程序管理"宿主
//      (容器里由 jzAttachVirtualProgramHostToCu 接上, 那时它们能起 JS 程序);
//      terminateProcess(pid) / focusProcess(pid) 永远失败(虚拟进程没有系统 pid)。
//
// 本测试不建任何真实窗口 => 可无头跑, 已进 ctest。
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

#include "JZApplication.h"
#include "JZDir.h"         // outFile(): 产物落 exe 边的目录, 不落当前工作目录
#include "JZVirtualDevice.h"
#include "JZVirtualWindow.h"
#include "JZCheckbox.h"
#include "JZLineEdit.h"
#include "JZLabel.h"
#include "JZImage.h"
#include "JZImageLabel.h"
#include "JZComputerUse/JZComputerUse.h"
#include "json/json.h"
#include <cstdlib>

static int g_fail = 0;

// 测试产物(模板 PNG / 整屏帧)落在 **exe 边的 <名>_out/**: 不能写裸文件名 —— 那是"当前工作
// 目录", 手动跑时常常是仓库根 (ctest 跑时是构建目录), 于是同一个测试两种地方落图, 仓库还会被弄脏。
static std::string outFile(const char* name)
{
    const std::string dir = jzApp->applicationDirPath() + "/virtual_cu_out";
    JZDir d;
    d.mkpath(dir);
    return dir + "/" + name;
}

static void check(bool ok, const char* msg)
{
    if (ok) {
        printf("  [ ok ] %s\n", msg);
    } else {
        printf("  [FAIL] %s\n", msg);
        ++g_fail;
    }
}

// 在布局树里按 id(= viewId/objectName) 找节点
static bool findById(const Json::Value& n, const std::string& id, Json::Value& out)
{
    if (!n.isObject())
        return false;
    if (n.isMember("id") && n["id"].asString() == id) {
        out = n;
        return true;
    }
    const Json::Value& kids = n["children"];
    if (kids.isArray()) {
        for (const auto& c : kids) {
            if (findById(c, id, out))
                return true;
        }
    }
    return false;
}

// 节点 rect 的中心 (**物理像素**, 可直接喂 click)
static bool rectCenter(const Json::Value& node, double& x, double& y)
{
    const Json::Value& r = node["rect"];
    if (!r.isObject() || r["w"].asDouble() <= 0)
        return false;
    x = r["x"].asDouble() + r["w"].asDouble() * 0.5;
    y = r["y"].asDouble() + r["h"].asDouble() * 0.5;
    return true;
}

// 找控件 + 给出它的中心 (脚本里就是这两步: 定位 -> 点击)
static bool locate(const std::string& title, const std::string& id, double& x, double& y)
{
    Json::Value env = JZComputerUse::layoutTree(title);
    Json::Value node;
    if (!findById(env["tree"], id, node))
        return false;
    return rectCenter(node, x, y);
}

int main(int argc, char* argv[])
{
    setvbuf(stdout, nullptr, _IONBF, 0);   // 无缓冲: 崩了也能看到走到哪一步
    JZApplication app;

    // ---- 被测应用: 一个"电源面板"窗口, 跑在虚拟桌面上 ----
    JZVirtualDevice desk(800, 600);
    desk.setDesktopBackground(JZColor(232, 232, 232, 255));

    JZVirtualWindow* panel = desk.createWindow(360, 220, "PowerPanel", 120, 90);
    // 控件挂到窗口的**客户区** (客户区那个真 JZWindow 才是控件树的根)
    JZCheckbox* power = new JZCheckbox(panel->client());
    power->setObjectName("btnPower");
    power->setText("Power");
    power->setGeometry(20, 20, 220, 40);
    power->show();

    JZLabel* stateLabel = new JZLabel(panel->client());
    stateLabel->setObjectName("lblState");
    stateLabel->setText("State: OFF");
    stateLabel->setGeometry(20, 80, 220, 30);
    stateLabel->show();

    JZLineEdit* note = new JZLineEdit(panel->client());
    note->setObjectName("editNote");
    note->setGeometry(20, 130, 220, 32);
    note->show();

    panel->renderNow();

    // ---- 把这块虚拟桌面接到 CU 上 (这就是 computeUse->setBackend(...) 那一步) ----
    JZComputerUse::setVirtualDesktop(&desk);
    check(JZComputerUse::isVirtualDesktop(), "CU 后端已切到虚拟桌面");
    check(JZComputerUse::virtualDesktop() == &desk, "后端就是这块桌面");

    printf("[链路] 截图 / 布局树\n");

    // ① 截图: 走桌面合成帧, 不抓屏
    const std::string shot0 = JZComputerUse::screenshot();
    check(shot0.rfind("data:image/png;base64,", 0) == 0, "screenshot() 返回 PNG dataURL");
    // ⚠ 只查前缀是不够的: 真屏抓图的 dataURL 前缀一模一样。把图解回来, 它必须就是**整块虚拟桌面**
    //   —— 2026-09-30 就是靠这条(以及像素族用例)发现 matchImage/matchColor 当时抓的是本机真屏。
    {
        const JZImage back = JZScreenShot::decodeDataUrl(shot0);
        check(back.width() == desk.desktopWidth() && back.height() == desk.desktopHeight(),
              "screenshot() 解出来就是虚拟桌面那一帧 (不是抓真屏)");
    }

    // ② 布局树: 按标题找窗口 -> 语义树
    Json::Value env = JZComputerUse::layoutTree("PowerPanel");
    check(env["source"].asString() == "semantic", "layoutTree 走语义树 (source=semantic)");

    Json::Value btn;
    check(findById(env["tree"], "btnPower", btn), "布局树里按 id 找到按钮 (viewId 稳定)");
    check(btn.isMember("checked") && btn["checked"].asBool() == false, "布局树里能读到状态 (checked=false)");
    check(btn["rect"].isObject() && btn["rect"]["w"].asDouble() > 0, "节点带物理像素 rect");

    // rect 是**物理像素** (= 桌面逻辑 × 桌面 scale; 本测无头 ⇒ scale=1, 与桌面像素同值)
    {
        const int dx = (int)btn["rect"]["x"].asDouble();
        const int dy = (int)btn["rect"]["y"].asDouble();
        check(desk.windowAt(desk.toLogical(dx), desk.toLogical(dy)) == panel,
              "rect 直接当桌面坐标用, 命中目标窗口");
    }

    printf("[链路] 点击 / 读状态\n");

    // ③ 点击: rect 中心(物理) -> 注入 -> 命中窗口 -> 投递控件
    double nx = 0, ny = 0;
    check(locate("PowerPanel", "btnPower", nx, ny), "定位到按钮中心 (布局树)");
    check(!power->isChecked(), "点击前未勾选");
    check(JZComputerUse::click(nx, ny), "click(物理像素坐标) 成功");
    check(power->isChecked(), "点击后控件状态变化 (能定位就能点中)");

    // ④ 读状态: 再取一次布局树 (走布局, 不碰像素)
    {
        Json::Value env2 = JZComputerUse::layoutTree("PowerPanel");
        Json::Value btn2;
        check(findById(env2["tree"], "btnPower", btn2) && btn2["checked"].asBool(),
              "读状态: 布局树里 checked=true");
    }

    // ⑤ 帧跟着状态变
    {
        // ⚠ 注入是**同步**的(控件状态立刻变), 但像素是**异步**的: setChecked -> update() ->
        //   JZWidget::invalidate() 走的是 `jzApp->postEvent(JZInvalidateEvent)`, 重绘要由窗口所在
        //   线程的**消息循环**那一轮 dealPaint 提交 (见 JZWin32Thread::processAndPaint)。
        //   本用例没有 exec 循环, 所以这里显式重绘一帧 —— 生产里脚本两条语句之间那一轮循环会做掉。
        //   (不补这一下, 取到的就是**点击前**那一帧, 断言假失败。)
        panel->renderNow();
        const std::string shot1 = JZComputerUse::screenshot();
        check(shot0 != shot1, "CU 截图跟着界面状态变化");
    }

    printf("[链路] 键盘 / 稳定 / 切窗口\n");

    // ⑥ 键盘: 点输入框拿焦点, 再输入文本
    {
        double ex = 0, ey = 0;
        check(locate("PowerPanel", "editNote", ex, ey), "定位到输入框中心");
        JZComputerUse::click(ex, ey);
        JZComputerUse::type("hi");
        check(note->text() == "hi", "type() 落到焦点控件 (lineEdit == hi)");
    }

    // ⑦ 稳定判定: 虚拟桌面下恒真 (注入是同步的)
    check(JZComputerUse::waitStable(100, 500), "waitStable() 恒真 (同步渲染, 不用等)");

    // ⑧ 切窗口
    check(JZComputerUse::focusWindow("PowerPanel"), "focusWindow 命中已存在的窗口");
    check(!JZComputerUse::focusWindow("NoSuchWindow"), "focusWindow 找不到时返回 false");

    // ⑨ 虚拟模式下**真的会去动真实系统**的那几条必须明确失败
    check(JZComputerUse::startProcess("cmd.exe") == 0, "startProcess 在虚拟桌面下不启动真实进程");
    check(!JZComputerUse::launch("cmd.exe", "", "PowerPanel", 100), "launch 不启动真实程序");
    check(!JZComputerUse::focusProcess("explorer"), "focusProcess(名字)找不到该虚拟进程 -> false");
    check(!JZComputerUse::terminateProcess("explorer"), "terminateProcess(名字)找不到该虚拟进程 -> false");

    // ⑨b 窗口/进程管理走**同一套语义**: 真能切前台、能摆窗口、能停桌面上的进程
    {
        JZVirtualWindow* tgt = desk.createWindow(200, 120, "FocusMe", 40, 40);
        desk.refresh();

        Json::Value wins = JZComputerUse::windows("{}");
        check(wins.isArray() && wins.size() >= 2, "windows() 拿得到桌面窗口表");
        Json::Value one = JZComputerUse::windows("{\"title\":\"FocusMe\"}");
        check(one.isArray() && one.size() == 1 && one[0]["title"].asString() == "FocusMe",
              "windows({title}) 按标题片段过滤");

        check(JZComputerUse::focusWindow("FocusMe"), "focusWindow 激活桌面上那个窗口");

        Json::Value st = JZComputerUse::windowState("{\"key\":\"FocusMe\",\"x\":123,\"y\":77}");
        check(st.isObject() && st["frame"][0].asInt() == 123 && st["frame"][1].asInt() == 77,
              "windowState 按**外框**坐标移动窗口");
        st = JZComputerUse::windowState("{\"key\":\"FocusMe\",\"w\":300,\"h\":200}");
        check(st.isObject() && st["client"][2].asInt() == 300 && st["client"][3].asInt() == 200,
              "windowState 按**客户区**尺寸改大小");
        st = JZComputerUse::windowState("{\"key\":\"FocusMe\",\"action\":\"minimize\"}");
        check(st["minimized"].asBool(), "windowState 最小化");
        st = JZComputerUse::windowState("{\"key\":\"FocusMe\",\"action\":\"restore\"}");
        check(!st["minimized"].asBool(), "windowState 还原");
        check(JZComputerUse::windowState("{\"key\":\"NoSuchWin\"}").isNull(),
              "windowState 找不到窗口 -> null（不假装成功）");
        check(JZComputerUse::windowState("{\"key\":\"FocusMe\",\"action\":\"爆炸\"}").isNull(),
              "windowState 不认识的 action -> null");
        (void)tgt;
    }

    printf("[链路] 多窗口: 命中按 z 序\n");

    // ⑩ 新窗口压住面板: 同一个点应该打在**上层**窗口上, 面板状态不变
    JZVirtualWindow* front = desk.createWindow(360, 220, "SecondWin", 150, 130);
    JZLabel* frontLabel = new JZLabel(front->client());
    frontLabel->setObjectName("lblFront");
    frontLabel->setText("front");
    frontLabel->setGeometry(10, 10, 200, 30);
    frontLabel->show();
    front->renderNow();

    power->setChecked(false);
    double bx = 0, by = 0;
    check(locate("PowerPanel", "btnPower", bx, by), "上层有窗口时仍能按标题定位到面板");
    JZComputerUse::click(bx, by);
    check(!power->isChecked(), "该点被上层窗口截住 (命中按 z 序, 与真桌面一致)");

    check(JZComputerUse::focusWindow("PowerPanel"), "focusWindow 把面板置顶");
    JZComputerUse::click(bx, by);
    check(power->isChecked(), "置顶后再点命中面板 (focusWindow 真的改变了 z 序)");

    printf("[链路] 退化兜底: 像素族(颜色查找)\n");
    // 目标**没有可访问布局**时只能靠像素定位。这里验证纯 C++ 的 matchColor:
    // 在虚拟桌面上真能找着东西, 且给的是**与布局/点击同一口径**的物理像素矩形。
    {
        const int IW = 120, IH = 80;
        std::vector<uint8_t> px((size_t)IW * IH * 4);
        for (size_t i = 0; i < px.size(); i += 4) {
            px[i] = 255; px[i + 1] = 0; px[i + 2] = 255; px[i + 3] = 255;   // RGBA 品红
        }

        JZVirtualWindow* pixelWin = desk.createWindow(200, 120, "PixelPanel", 430, 30);
        JZImageLabel* iconLabel = new JZImageLabel(pixelWin->client());
        iconLabel->setObjectName("imgIcon");
        iconLabel->setGeometry(40, 20, IW, IH);
        iconLabel->setImage(JZImage::fromRGBA(px.data(), IW, IH));
        iconLabel->show();
        pixelWin->renderNow();
        desk.activate(pixelWin);        // 置顶: 保证这块图案在合成帧里不被别的窗口压住

        const JZPoint origin = desk.clientToScreen(pixelWin, 40, 20);
        const double ex = desk.toPhysical(origin.x()) + IW * desk.scale() * 0.5;
        const double ey = desk.toPhysical(origin.y()) + IH * desk.scale() * 0.5;
        const double tolPx = 2.0;

        const CuRect col = JZComputerUse::matchColor("#FF00FF", CuRect());
        printf("  [info] matchColor  -> (%.2f, %.2f, %.2f, %.2f)\n", col.x, col.y, col.w, col.h);
        check(col.w > 0 && col.h > 0, "matchColor 命中唯一的颜色块");
        check(std::fabs((col.x + col.w * 0.5) - ex) <= tolPx &&
              std::fabs((col.y + col.h * 0.5) - ey) <= tolPx,
              "颜色命中中心 == 控件桌面坐标");

        check(JZComputerUse::click(col.x + col.w * 0.5, col.y + col.h * 0.5),
              "用 matchColor 的命中矩形点击成功");
        check(desk.activeWindow() == pixelWin, "点击后该窗口被激活");

        check(JZComputerUse::matchColor("#00FF00", CuRect()).w <= 0,
              "找不到的颜色返回未命中 (不假装成功)");
    }

    printf("[链路] 收尾\n");
    // ⑪ 可以切回真实桌面
    JZComputerUse::setVirtualDesktop(nullptr);
    check(!JZComputerUse::isVirtualDesktop(), "setVirtualDesktop(nullptr) 切回真实桌面");

    // ⑫ 无障碍(UI Automation): 真桌面下读一个**外部**程序的**结构化**控件树。
    //   ⚠ 这条要真桌面、还会弹一个窗口 ⇒ 默认**不跑**(设 JZ_CU_UIA_TEST=1 才跑) —— 无头/CI
    //     不该因为它失败。它验的是"自绘界面唯一那条不靠像素的路"通不通。
    {
        char uiaBuf[8] = {};
        const bool wantUia = GetEnvironmentVariableA("JZ_CU_UIA_TEST", uiaBuf, sizeof(uiaBuf)) > 0
                             && uiaBuf[0] == '1';
        if (wantUia) {
            printf("[无障碍] 起一个记事本, 用 UIA 读它的结构化树\n");
            const DWORD pid = JZComputerUse::startProcess("notepad.exe");
            if (pid == 0) {
                printf("  [跳过] notepad.exe 没起来\n");
            } else {
                JZComputerUse::focusProcess(pid);   // 提到前台: 下面用"前台窗口"当目标
                Sleep(1500);                        // 等它把窗口画出来
                Json::Value env = JZComputerUse::layoutTree("");
                const std::string source = env.isMember("source") ? env["source"].asString() : "";
                printf("  [info] layoutTree 来源: %s\n", source.empty() ? "(null)" : source.c_str());
                check(source == "uia", "外部程序走无障碍(UI Automation)拿到结构化树");
                if (env.isMember("tree") && env["tree"].isMember("children")) {
                    const Json::Value& kids = env["tree"]["children"];
                    printf("  [info] 子节点 %u 个, 前几个: ", (unsigned)kids.size());
                    for (Json::Value::ArrayIndex i = 0; i < kids.size() && i < 6; i++) {
                        const Json::Value& k = kids[i];
                        printf("%s/%s ", k.isMember("role") ? k["role"].asString().c_str() : "?",
                               k.isMember("text") ? k["text"].asString().c_str() : "");
                    }
                    printf("\n");
                }
                JZComputerUse::terminateProcess(pid);
            }
        } else {
            printf("[无障碍] 跳过真桌面 UIA 用例 (设 JZ_CU_UIA_TEST=1 可跑; 它会弹一个记事本)\n");
        }
    }

    const std::string framePath = outFile("cu_virtual_frame.png");
    if (desk.screenshot().save(framePath))
        printf("  [info] 已保存整屏帧: %s\n", framePath.c_str());

    printf(g_fail == 0 ? "[链路] 全部通过\n" : "[链路] 失败 %d 项\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
