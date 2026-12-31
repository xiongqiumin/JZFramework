# TODO（挂起事项）

> 只记「已经想清楚、但暂时不做」的事。每条写清：为什么、怎么做、怎么验收、动哪些文件。
> 有结论不再改动的「否决项」记在文末，避免下次又被提出来。

---

## T2 D2D-only 的全量测试基线

**现状**（2026-12-01）

- GDI+ 后端已于 2026-11-30 删除，唯一后端是 Direct2D：窗口 `ID2D1HwndRenderTarget`，离屏 `ID2D1WicBitmapRenderTarget`。
- 全量 `ctest --test-dir build -C Debug`：66/67，通过项含 `game.*` 7/7（含 `game.scene_stack` 35 checks）。
- 唯一失败 `virtual_device` 的 2 条为已知基线遗留：
  1. `scale=2.0` 时客户区合成位置；
  2. 拖动中 `PrintWindow` 抓到旧帧。
  两条用 `git stash` 验证过是 D2D 迁移前就存在的，不是新回归。

**待办**

1. 决定是修掉这 2 条，还是把断言标成 `expected failure` 并写原因；
2. 每次改共享头类布局后，全量重编所有 test target，再跑一次全量；
3. 日常至少跑 `game.*` + `widget.test_painter` + `core.test_core` + `audio.test_audio`。

**验收**：全量 67/67，或明确只剩这两条有文档记录的基线失败。

---

## T4 JZGame 安装包验证（Release + `build/install`）

**现状**：`JZGame` 已改成独立 DLL 并进默认构建，`JZFramework::JZGame` 导入目标写好了，
但**还没有真实外部工程消费过**；上次 Release/install 验证被打断。

**待办**

1. `cmake --install build --config Release --prefix build/install`；
2. 检查 `bin/JZGame.dll`、`lib/JZGame.lib`、`include/JZFramework/JZGame/**`；
3. 拿 `build/agent_env/workspace/cli3/snake` 那类 `find_package` 工程链 `JZFramework::JZGame` 编一次，
   运行确认 DLL 在 exe 旁、`JZGAME_DYNAMIC`/`HAS_JZGame` 正确带出。

**验收**：外部工程零改动即可链接；Debug/Release 后缀（`JZGame.dll` / `JZGamed.dll`）都对。

---

## T7 离屏绘制的固定开销 + 精灵命令数（性能）

**现状**（2026-12-30 更新：① 已做；③ 待做）

- ① **已完成**（2026-12-30）：`jzRenderLayerToImage` 按线程缓存一份离屏 `JZD2DBackend`
  （`JZWidget/windows/JZD2DBackend.cpp` 末尾的 `offscreenReuse()`），尺寸变了才 `destroy()+init()`；
  顺带把"image RGBA -> WIC BGRA 预乘"的逐像素 float 乘加换成 256x256 预乘查表（与 float 逐像素一致，
  已用脚本核对 65536 组合 0 差异）。`sprite_bench` 的 `empty painter`（= 每次 `JZPainter(JZImage&)`
  的固定开销）：
  | 配置 | 改前 | 改后 |
  |---|---|---|
  | Debug 800x600 | 14.6 ms | **3.0 ms** |
  | Release 800x600 | （未测） | **0.97 ms** |
  剩下 3.0ms 全在 `renderToImage` 自己的两趟像素转换（预乘 + 反预乘各 1.35ms，Debug）和一次
  WIC bitmap Lock/Unlock —— 也就是"每次调用都要把整张 image 读进来再写回去"，不是后端初始化。
  ⚠ **踩坑**：缓存对象**不能**是带析构的 `thread_local` —— 它会在 main 返回后的 CRT 收尾阶段
  释放 D2D/WIC/COM（还 `CoUninitialize`），把进程 stdio 收尾弄坏：`test_widget_image.exe > out.txt`
  从输出 3.9KB 变成 0 字节（进程 rc 仍是 0，只是最后一轮 stdout flush 没发生）。所以现在是
  `thread_local JZD2DBackendReuse* = new ...`（故意不析构，由进程结束回收）。
  回归用例在 `test/widget/image/test_painter.cpp` 末尾（"离屏后端复用的语义安全"7 条：
  底色保留 / 逐像素可复现 / 换尺寸重建 / 换回原尺寸 / 不串像素 / 半透明叠加）。
- ② 待做：bench 输出增加「已扣固定开销」一列，并注明 Release 配置。
- ③ 待做（现在才有意义——固定开销已经不再是主导）：精灵压平变换，见下表。

**原始现状**（2026-11-30，Debug，本机）

- `sprite_bench` 新增的 `empty painter` 探针：只 `JZPainter p(img);`（一条绘制都不发）就要 **17.9ms**。
- 根因：`jzRenderLayerToImage()` 每次都 `JZD2DBackend backend;` **新建一个后端**（D2D factory + WIC + 渲染目标），
  见 `JZWidget/windows/JZD2DBackend.cpp` 末尾。
- 所以 bench 里所有 `us/call` 都被这 17.9ms 平摊污染（N=10000 时每个调用虚增 1.8µs）；
  之前「每条 D2D 命令约 3µs」的结论**不成立**，是没扣固定开销算出来的。

**校正后**（Debug，已扣固定开销；Release 会低一个量级，需重测）

| 操作 | 实测 |
|---|---|
| `empty painter`（固定） | 17.9 ms / 次 |
| `drawPixmap` | ≈1.5 µs |
| `setTransform`（不同 / 相同矩阵） | ≈0.8 / ≈0.64 µs |
| `save/restore` 一对（2 条命令 + 2 次状态拷贝 + 分配） | ≈7.9 µs |

结论：**先修固定开销，再谈微优化**；且必须用 Release 基线——Debug 下 `JZFont`/`JZBrush` 拷贝 0.25~0.27µs，
明显被 debug iterator 放大，据此做取舍会误导。

**方案（按收益排序）**

| 步 | 内容 | 预期 |
|---|---|---|
| ① | ~~复用离屏后端~~ **已做**（2026-12-30） | 14.6ms → Debug 3.0ms / Release 0.97ms |
| ② | bench 输出增加「已扣固定开销」一列，并注明 Release 配置 | 数字可横向比较 |
| ③ | 精灵压平变换：`JZSprite::draw` 在 `rotation==0 && scale==1 && !flipX && painter 矩阵轴对齐` 时走 `onDrawDirect(p, body())`，不产生 Push/Change/Pop | 每精灵 4 条命令 → 1 条 |
| ④ | （最后）任务池化 / 轻量 Push（去掉 font/brush），只省 C++ 的 1~1.6µs | 收益最小 |

**③ 的坑（必须一起处理）**

- 相机矩阵：不能忽略 `p->transform()`；轴对齐时把矩形变换后再传，含旋转则回落；
- `opacity` 是 painter 的跨调用残留状态，快路径必须显式 `setOpacity(alpha)`，否则会沿用上一个精灵的透明度；
- 描边仍要 `setPen`（一条 Change），带描边的图元收益打折；
- `JZAnimatedSprite`（帧在变）、`JZLineSprite`（端点不在 AABB 中心）、`JZTextSprite`（宽度是估算）不实现 direct。

**验收**

- `sprite_bench` 的 `empty painter` < 1ms（**已达标**：Release 0.97ms；Debug 3.0ms）；
- 1000 个纹理精灵在 Release 下 `draw` < 3µs/sprite；
- 三个小游戏行为不变（`danmaku` 掉血、`mario` 吃币、`war` 交战）。

**动哪里**：`JZWidget/windows/JZD2DBackend.cpp`（`jzRenderLayerToImage`）、`JZGame/JZSprite.{h,cpp}`、
`JZGame/JZSpriteItems.{h,cpp}`、`test/game/bench/sprite_bench.cpp`。

---

## T8 随机地图 + 统一地形 + 多格 tile pattern

**现状**（2026-12-01）

- `JZTileMap` 是单格 id、等宽图集；`JZTileAutoTiler` 逐格掩码，已支持 4/8/Hex、blob47、变体池，**地形过渡本身已有**。
- war 已分离语义层 `m_terrain` 与渲染层 `m_map`/`m_roadMap`/`m_seaMap`；但地形态配置仍硬编码在 `war_scene.cpp`/`terrain_tiles.h`。
- `war_random_map` 是 war 专用生成器（0 草 / 1 路 / 2 海），不是通用随机地图。
- 多格固定图（例如 2×1 草丛）**还没有**：`JZTileMap` 不支持“一格宽 2 格”的 tile，也不应该支持。

**设计口径**

- **多格图 = tile pattern（固定 w×h 的 tile id 排列），不是整张 sprite**；
- 语义层永远一格一个 id；pattern 只改渲染层，不影响寻路/碰撞；
- 默认 pattern 只放同地形内部，并要求 footprint 外扩 1 格也是同类地形（安全边），不碰过渡；
- 只有 pattern 必须跨草地/水岸时才做边界变体（水在左/右/上/下），按邻居掩码选 pattern；
- 顺序：语义地形 → 连通性/保护区修复 → autotile → pattern 覆盖 → 渲染；
- pattern 原子放置：越界、地形不符、压保护区、与其它 pattern 重叠就整体跳过，不拆分；
- 随机数由 seed 驱动，同 seed 生成完全一致；每格变体继续用现有 `(col,row,seed)` hash。

**建议数据**

```cpp
struct JZTerrainDef {
    int id;
    bool walkable;
    float moveCost;
    JZTileAutoTiler::Neighbors neighbors;
    std::vector<int> maskTable;   // 4/16/256/64 项
    std::vector<int> variants;
    int fallback;
    JZTileAutoTiler::OutOfBounds oob;
    std::string name;
};

struct JZTilePatternDef {
    std::string id;
    int w = 1, h = 1;
    std::vector<int> tiles;       // 行优先；-1 = 保留底层
    std::vector<int> allowTerrain;
    int weight = 1;
    bool allowFlipX = false;
    bool allowRotate = false;
};
```

**实施步骤**

1. `JZTerrainDef` + `TerrainPalette`，把 war 的草/路/海抽成配置驱动；
2. 新增 `JZGame/JZTilePattern.{h,cpp}`：`JZTilePatternDef` + `JZTilePatternPlacer`（`canPlace`/`place`/`apply`），用 `JZTileMap::setTile` 写渲染层；
3. 导出脚本/`terrain_tiles.h` 增加 pattern 用的 tile id；war 先加 2×1 草丛，验证固定拼接；
4. 生成器先做“全草 + 2×1 pattern”最小闭环，再加噪声/区域、河流/道路、保护区与连通性修复；
5. 新增测试：pattern 不拆、不重叠、不越界、不改语义层、同 seed 可复现。

**验收**

- 2×1 草丛在随机地图上整块出现/整块消失，接缝固定；
- pattern 不压水/路/城堡/资源点，不改 `walkable`；
- 同 seed 重建地图逐格一致；
- `game.*` 全过，war 可正常寻路/交战。

**动哪里**：`JZGame/JZTilePattern.{h,cpp}`（新增）、`JZGame/JZTileMap.*`（原则上不改）、
`test/game/war/war_scene.cpp`、`war_random_map.*`、`tools/export_assets.py`、`terrain_tiles.h`、
`test/game/`（新增 pattern 测试）。

---

## 否决项（已有结论，别重复提）

| 提案 | 否决理由 |
|---|---|
| 给 D2D 后端实现 `ID2D1DCRenderTarget` + DIB，以支持离屏 | 那是让 GPU 后端走 WARP 软件光栅，方向错了；当前已改用 WIC bitmap 离屏 |
| 恢复 GDI/GDI+ 后端或做双后端回退 | 2026-11-30 已删除 GDI+，统一 D2D；只保留一套渲染路径 |
| 虚拟桌面 GPU 合成 / D2D1.1 Effect 整链迁移 | 宿主窗口小，CPU 离屏 + 主线程合成已够；GPU 化要换 DXGI swap chain、跨线程纹理同步和异步回读，收益不抵成本 |
| 窗口级控件引用（焦点/鼠标抓取/悬停/输入屏蔽）改成 `JZObjectPointer` 弱引用 | 弱引用失效点仍在 `~JZObject`，等于还靠析构钩子，却要多付出处处判空、类型转换与热路径开销；`JZObjectPointerGuard` 还会拿 `globalLock`（有自锁死风险）。裸指针 + 两个入口（`~JZWidget` / `setParentWidget`）清理是穷尽的 |
| 给 `m_focusWidget` 等改成「焦点路径索引」 | 所有派发路径要重算、树变了要修，比现状更容易错 |
| JZWidget 全面 Pimpl（消 C4251） | 交付前提改成「同工具集 + 同 CRT + 同配置重编」，不为此重构几百个导出类 |
| 在 JZGame 自研刚体物理（质量/冲量/摩擦/弹性/堆叠/关节/CCD/斜坡） | 已定档只做「运动学 + 碰撞查询」：`JZPhysicsWorld` 管重力积分、轴分离扫掠移动、射线、接触/触发；静态形状按外接框、无旋转动力学。真需要刚体就直接嵌 Box2D 写薄适配层，不自研约束求解器 |
