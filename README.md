# 游影小憩 · GameAutoSuspend

> 旧名「游戏失焦自动挂起」。一个 Windows 桌面工具：游戏窗口失焦时自动挂起其进程树，回到游戏时自动恢复，省下后台占用。

纯 Win32 C++ 原生实现，**单个 exe、零运行时依赖**——不需要 .NET，也不需要 VC++ 运行库。MIT 许可。

## 功能

- **准星取窗口**：未绑定时把准星拖到游戏窗口上松手，直接设为主目标；已绑定时追加进进程树
- **进程树冻结**：捕获主目标及其子进程树，失焦后整树挂起（CPU/GPU 归零）；列表中每行带复选框，取消勾选的进程不参与冻结
- **自动恢复**：前台窗口重新指向目标进程树时自动解冻并还原
- **应急通道**：`Ctrl+Alt+U` 全局热键、托盘菜单、界面按钮均可强制恢复
- **记住勾选**：取消勾选的进程按游戏记住，下次捕获同一游戏时自动套用
- **启动后待在托盘**：在设置里勾选后，以后打开程序不弹出窗口，只在托盘待命，双击托盘图标可打开窗口
- **进程树自动刷新**：游戏运行中新启动或退出的进程会自动出现在列表里
- **可配置延时**：最小化等待 / 解冻还原 / 失焦判定，设置保存在 `%APPDATA%\GameAutoSuspend\native_config.ini`
- **退出/注销/关机自动恢复**：不会因为程序退出或系统关机把游戏永久挂起
- **单实例运行**：重复打开时提示并退出，避免两个实例重复挂起、恢复不彻底
- **主题选择器**：右上角分段滑块「浅色 / 深色 / 跟随系统」，点哪段滑块滑到哪段；跟随系统时自动跟随 Windows 明暗变化，选择会记住
- **Windows 11 Fluent 界面**：圆角控件、Mica 背景、深浅两套配色；滚动条使用系统原生样式

## 快速开始

1. 从 Releases 下载 `GameAutoSuspendNative.exe`，放到任意目录（单文件，无需附带 manifest）
2. 双击运行，UAC 弹窗点「是」（exe 声明了 `requireAdministrator`）
3. 点「捕获当前窗口（3 秒后）」，立刻 Alt+Tab 切到游戏窗口
4. 3 秒后状态显示「已捕获」，进程树列出目标进程
5. Alt+Tab 切走约 0.6 秒后自动冻结；切回游戏自动恢复

> 游戏请改用**无边框窗口**，并先手动存档。不要用带反作弊的游戏测试，不要高频反复冻/解。

## 从源码编译

环境：Visual Studio 2022 Build Tools + Windows SDK。`build_native.bat` 会用 `vswhere` 自动探测 MSVC 与 Windows SDK 路径，无需手改；探测失败时可按脚本顶部注释手动指定。

```bat
build_native.bat
```

脚本会先把 `assets/*.b64` 解码为图标文件，再用 MSVC x64 `cl.exe /utf-8 /EHsc /MT /O2` 编译，最后用 `mt.exe` 嵌入 `requireAdministrator` manifest，产出 `GameAutoSuspendNative.exe`。

图标以 base64 文本形式入库（`.b64`），是因为 GitHub 的文本上传通道不支持二进制；`assets/make_icon.py` 可重新生成这些图标。

## 项目结构

```
GameAutoSuspendNative.cpp      原生版全部源码（Win32 + GDI，约 2600 行）
GameAutoSuspendNative.rc       图标资源
GameAutoSuspendNative.exe.manifest   requireAdministrator
build_native.bat               一键编译脚本（含图标解码）
assets/                        图标（base64 文本）+ 生成脚本
docs/DESIGN_SPEC.md            界面设计规范
```

## 测试开关

供自动化验证使用，均不读写注册表、不抢焦点：

| 参数 | 作用 |
|---|---|
| `--offscreen` | 启动即把窗口移到屏幕外，`WM_WINDOWPOSCHANGING` 硬保护防止移回；窗口永不出现在屏幕上 |
| `--no-hooks` | 不安装 `WH_MOUSE_LL` 全局鼠标钩子 |
| `--force-theme=dark\|light` | 启动时强制配色，优先级高于配置文件里的主题模式（不读写系统主题） |
| `WM_APP+100` | 运行中切换主题，`wParam` 0=light / 1=dark / 2=跟随系统；会覆盖 `--force-theme` 的启动值（改的是实际主题模式） |
| `WM_APP+101` | 模拟跨屏 DPI 变化，`wParam` = 新 DPI（无指针，便于后台验证） |

## 已知限制

- 只冻结捕获时确定的进程树；冻结后新启动的独立进程（如反作弊服务）不在树内
- 被冻结进程仍占用 RAM
- 独占全屏游戏需先改为无边框窗口
- 若 Windows 无法完成切回（挂起进程不响应窗口消息），用应急通道手动恢复

## 许可

MIT — 见 [LICENSE](LICENSE)。
