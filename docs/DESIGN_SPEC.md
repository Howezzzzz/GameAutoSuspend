# GameAutoSuspend 界面设计规范

> 依据：**Microsoft Windows 11 Design Guidelines**（Fluent Design）＋ 8px 网格体系。
> 本文件是界面的唯一真源；`GameAutoSuspendNative.cpp` 中所有布局坐标必须引用
> 「设计常量」一节的常量，禁止在 `BuildUi()` 里写魔法数字。

## 1. 网格与间距

采用 **4px 基础网格**，主要间距取 4 的整数倍：

| 常量 | 值 | 用途 |
|---|---|---|
| `PAD_PAGE` | 28 | 页面左右外边距（卡片到窗口边缘） |
| `PAD_CARD` | 20 | 卡片内边距（标题/内容到卡片边缘） |
| `GAP_CARD` | 12 | 卡片之间、同一行控件之间的间距 |
| `GAP_COL` | 16 | 两列布局之间的列间距 |

**对齐规则**
- 所有卡片左右边界统一由 `PAD_PAGE` 推导，不单独指定。
- 卡片内所有内容左边界统一为 `CONTENT_L = PAD_PAGE + PAD_CARD = 48`。
- 右对齐控件（解除绑定、绑定、退出）一律贴 `ContentRight(hwnd)`，保证右边缘成一条直线。

## 2. 控件尺寸阶

| 常量 | 值 | 用途 |
|---|---|---|
| `H_BTN_MAIN` | 36 | 主操作按钮（捕获、立即恢复/紧急解冻） |
| `H_BTN` | 32 | 次级按钮（绑定、解除绑定） |
| `H_INPUT` | 24 | 输入框 / 只读信息框 |
| `H_CHK` | 26 | 复选框行高 |
| `H_LABEL` | 18 | 字段标注（caption）高 |

**约束**：同一行内控件高度差不超过 4px；标注文字与相邻输入框**垂直居中对齐**（`y = 输入框y + (H_INPUT - H_LABEL)/2`）。

## 3. 字体阶（字号随 DPI 用 MulDiv 换算）

| 级别 | 字体 | 用途 |
|---|---|---|
| 页面标题 | Segoe UI Variable Display 20pt SemiBold | 「游影小憩」（旧名「游戏失焦自动挂起」） |
| 状态值 | Segoe UI Variable Display 22pt SemiBold | 「未捕获 / 已冻结 / 已恢复」 |
| 卡片标题 | Segoe UI Variable Text 8pt | 「状态」「目标游戏」「设置」 |
| 正文 | Segoe UI Variable Text 9pt | 输入框、按钮、列表 |
| 辅助说明 | Segoe UI Variable Text 8pt（dim 色） | 字段标注、白名单提示 |

## 4. 色彩（自动跟随系统明暗主题）

| 角色 | 说明 |
|---|---|
| `g_bg` | 窗口底（Mica 背景） |
| `g_card` | 卡片表面（比底色亮/暗一档） |
| `g_input` | 输入框内表面 |
| `g_border` | 卡片与控件描边（1px） |
| `g_text` / `g_textDim` | 主文本 / 次要文本 |
| `g_accent` | 系统强调色（读注册表 `AccentColor`），仅用于主按钮与勾选态 |

**使用约束**：一屏内强调色元素 ≤ 2 个（主按钮 + 勾选框），避免视觉噪音。

## 5. 页面结构

```
页头      标题 20pt + 副标题 8pt          y = 22
卡片 1    状态       CARD1_Y = 96   H = 132
卡片 2    目标游戏   CARD2_Y = 240  H = 252
卡片 3    设置       CARD3_Y = 504  H = 112
底部操作  FOOTER_Y = 628（三段按钮 + 白名单提示）
```

卡片纵向节拍：`下一卡 Y = 上一卡 Y + 高度 + GAP_CARD`，修改高度只需改常量。

## 6. 卡片内部的排版模式

**卡片 2（信息最密集）用三层结构**，每层只承担一件事：

1. **主操作层**：捕获按钮（强调色）+ 准星图标按钮（左对齐）＋ 解除绑定（右对齐）
2. **次要操作层**：标注 + 输入框 + 按钮（三段式，按钮右对齐，输入框吃掉剩余宽度）
3. **内容层**：进程树 / 消息 两列，等宽（`colW = (W - GAP_COL) / 2`），列内标注行左对齐、行内操作按钮（移除所选）右对齐到列右边界

**卡片 3（设置）左右分区**：左侧 3 个等宽输入框（100px + 12 间距），右侧复选框组起点 `L + (fw+fgap)*3`，两组互不重叠。

## 7. 反例（禁止再出现）

- ❌ 标注框宽 60 而输入框从 +48 开始 → 文字与输入框重叠 12px
- ❌ 一行内塞 6 个控件（捕获/准星/标注/输入框/绑定/解除绑定）
- ❌ 底部按钮用固定宽度且不贴右边界 → 右侧留白 92px
- ❌ 卡片高度写死但与内容不匹配 → 内容溢出卡片或被裁切
- ❌ 把 GDI `RoundRect` 的 `w/h` 参数当"半径"用 —— 它是**椭圆直径**，传 6 实际只得到半径 3，勾选框会变成近直角
- ❌ 给 EDIT/LISTBOX 自定义描边却让客户区覆盖整个窗口 —— 控件聚焦时会整片重绘，把描边和圆角盖掉（必须 `InflateRect(-B_CTL)` 内缩，或让描边画在非客户区）

## 8. 圆角与描边体系（v1.11 起为唯一真源）

```cpp
R_CTL = 12    // 输入框/消息框/进程树列表：等效半径 6（配 H_INPUT=24）
R_CHK = 10    // 勾选框（18×18）：等效半径 5，r/边 ≈0.28，与按钮同比例
R_BTN = 14    // 主/次按钮：等效半径 7
B_CTL = 1     // 控件描边宽度（客户区按此内缩，控件绘制碰不到描边环）
```

- **命名约定**：常量值是 GDI `RoundRect` 的"椭圆直径"，等效半径 = 常量 / 2。新增控件圆角一律引用常量，禁止写魔法数。
- **三态描边色**：静止 `g_border` / 悬停 `BlendColor(g_border, g_text, 25)` / 聚焦 `g_accent`，三态都必须四边闭合、四角为所在表面色。
- **绘制顺序（不可颠倒）**：⓿ 深色滚动条覆盖（`PaintScrollbarOverride`，仅深色主题 + 带 `WS_VSCROLL` 的控件）→ ① 遮四角楔形（`MaskCtlCorners`，颜色由 `SurfaceColorForCtl()` 按控件落在哪张卡片反推）→ ② 填充环带（外圆角 region 减内缩圆角 region，`rIn = rOut - 2*b` 保证内外弧同心）→ ③ 控件自身画内容。⓿ 必须在最前，否则滚动条会盖住描边环右列。
- **控件客户区**：无滚动条控件必须 `WM_NCCALCSIZE` 内缩 `Scale(B_CTL)`；带滚动条控件必须交回系统（否则文字被滚动条盖住）。`MakeFluentCtl` 装完子类过程后要补 `SetWindowPos(SWP_FRAMECHANGED)`，否则内缩不会下发。
- **兜底**：主消息循环 `DispatchMessageW` 之后对 Fluent 控件补一次描边，覆盖"EDIT 聚焦时绕过 WM_PAINT 直接 GetDC 铺底色"的路径（实测代价 ≈2.9ms/键，可接受）。

### 8.1 滚动条配色与几何（v1.12，含 DEF-v112-01 修复）

| 元素 | 深色主题 | 浅色主题 |
|---|---|---|
| 滚动条槽 | `g_card` = `RGB(43,43,43)` | 系统样式（`RGB(240,240,240)`） |
| 滚动条滑块 | `BlendColor(g_card, g_text, 20)` = `RGB(85,85,85)` | 系统样式 |
| 两端箭头 | 可滚 `RGB(85,85,85)` / 不可滚 `g_border` = `RGB(64,64,64)` | 系统箭头 |
| 形状 | 圆角胶囊，左右各内缩 `Scale(3)` | 系统 |

- **为什么不能只靠主题类**：`SetWindowTheme(h, L"DarkMode_Explorer")` 只对 `EDIT` 生效；`LISTBOX` 连 uxtheme `SetPreferredAppMode(ForceDark)`（序号 135）都不认，仍画浅色经典滚动条。因此最终由 `PaintScrollbarOverride()` 在非客户区整条覆盖像素。
- **几何必须取系统布局（硬约束）**：滑块矩形用 `GetScrollBarInfo(h, OBJID_VSCROLL)` 的 `xyThumbTop / xyThumbBottom`，箭头区高度用 `dxyLineButton`。**禁止**按「整条高度」自己反算滑块位置——系统两端各留一个箭头按钮（225% DPI 下 38px），自己算会让滑块在顶端高出 38px、底端低出 38px，而命中判定仍由系统按箭头区/轨道/真滑块进行，结果就是「按看得见的滑块拖，列表纹丝不动」（DEF-v112-01）。最小滑块高度取 `dxyLineButton`（= 一个箭头，本机 38px）：`GetScrollBarInfo` 在滑块缩到最小时只报 `arrow/2`（19px），但系统**实际绘制**的下限是 38px（浅色实测 976..1014），照报告值画会得到一个 19px 的圆点；只向下补齐（`th.bottom = th.top + min`），不动起点，端点拖动已验证不是死区。圆角直径必须 `min(宽, 高)`，否则直径大于高度会画成椭圆（OBS-v112-03）。
- **不可滚动的视觉语义**：0 条 与 内容不足一屏 一律为「槽 + 灰箭头、无滑块」，不允许一个画纯槽色、另一个画整条滑块色。
- **交互绝不重写**：拖滑块 / 点槽 / 箭头区 / 滚轮 / 键盘 / `LB_SETTOPINDEX` 全部仍由系统滚动条处理；滑块像素取自 `GetScrollBarInfo` 的 `xyThumbTop/xyThumbBottom`，因此画出来的滑块与可拖动热区共心（实测顶端/中段/底端三组偏差 ≤1px）。
- **`rgstate[2]` 的 `STATE_SYSTEM_INVISIBLE` 不可作为「无滑块」判据**：实测多行 `EDIT` 在 `nPos=0` 时会置该位，但 `xyThumbTop/xyThumbBottom` 仍是正确值（`SB_PAGEDOWN` 后 979..998、`SB_BOTTOM` 后 1070..1089 逐位置跟随）。只有 `GetScrollBarInfo` 返回 0、或 `rcScrollBar` 为空时才走退化路径。
- **两种控件的「不可滚动」表现差异是系统自带的**：空 `LISTBOX` 会直接隐藏滚动条（客户区铺满整宽，无槽无箭头）；内容不足一屏的 `EDIT` 仍保留滚动条。深色覆盖层只保证「不可滚动时一律不画滑块（槽 + 灰箭头）」，不会为 LISTBOX 凭空画一条压在列表内容上的假滚动条。
- **浅色不得变黑**：`PaintScrollbarOverride()` / `EnsureScrollbarPainted()` 在 `!g_dark` 时直接返回，浅色主题保持系统样式（回归必验）。
- **滚轮路径**：Win10+「滚动非活动窗口」会把滚轮直接交给控件滚动，消息不一定回到主消息循环，因此除 `WM_NCPAINT` 外，控件 `WM_MOUSEWHEEL` / 主窗口 `WM_MOUSEWHEEL`→`WM_APP_SBPAINT`（PostMessage，排在本轮输入之后）都要补绘；实测滚轮 11 格逐帧 0 浅色帧。
- **画面归属（三层兜底）**：系统有多个路径会绕过 `WM_PAINT` / `WM_NCPAINT` 直接重画滚动条（`LB_SETTOPINDEX`、滚动条拖拽的模态追踪循环、主题刷新），画完不通知任何人，表现为「界面深色但滚动条忽然变浅，直到下一条消息」。因此：① `WM_NCPAINT` 里即时覆盖；② 按住滑块期间开 40ms 补偿定时器；③ 300ms 看门狗 `EnsureScrollbarPainted()` 采样条带中线像素，非槽色/滑块色就整条补绘（正常状态零绘制开销）。
- **滚动条宽度**：用「窗口宽 − 客户区宽」反算，不查 `SM_CXVSCROLL`，避免高 DPI 下取错。
