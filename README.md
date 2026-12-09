<p align="center">
  <img src="docs/images/logo.svg" width="72" alt="logo">
</p>

<h1 align="center">AI Mac 小屏幕</h1>

<p align="center">桌上的一台 AI 状态小电脑 —— ESP8266 · 开源硬件 · 桌面伴侣</p>

<p align="center">
  中文 ·
  <a href="README.en.md">English</a>
</p>

<p align="center">
  <a href="https://mac.qust.me">官网</a> ·
  <a href="https://mac.qust.me/#flash">网页刷机</a> ·
  <a href="https://github.com/sonicmingit/esp8266-codex/releases/latest">下载</a>
</p>

<p align="center">
  <img src="docs/images/hero.jpg" width="640" alt="AI Mac 小屏幕">
</p>

一块 240×240 的复古小电视，放在桌上实时显示 **Claude Code / Codex CLI / Gemini（Antigravity）在干什么、额度还剩多少**。不需要额外 API key：数据来自本机已有的 CLI 登录凭据、会话日志或 OAuth 授权，由 Mac / Windows 桌面桥接程序或 Linux Bridge 提供给设备。Windows 版支持 USB 有线优先，Linux Bridge 提供网页控制台、多设备管理、登录密码保护和定时消息。

## 项目归属与本分支更新

本仓库基于原作者的 [pengchujin/esp8266-ai](https://github.com/pengchujin/esp8266-ai)。上游项目的 ESP8266 硬件与固件、Mac / Windows 桥接程序，以及桌宠、音乐、网速等原有功能归属于原作者及上游贡献者。本分支由 sonicmingit 维护，不改变上游归属，也不代表上游作者。详细版权与许可见 [NOTICE.md](NOTICE.md)。

本分支跟进并整理了上游已公开的修复，同时增加个人使用所需的扩展：

- [Windows PC 接收端](windows-app/AIClockReceiver/README.md) `0.4.8-sonic` 支持单宠物、双栏、贴边窄栏与「已启用总览」模式。可吸附屏幕左右两边，分别为 Claude、Codex 选择 Petdex 动态宠物，支持 Gemini 额度展示，并切换已用或剩余额度。
- 合并上游 Pull Request [#2、#10、#11、#16、#19、#21](docs/PR-UPGRADE-2026-08-11.md) 中适合本分支的修复与功能。
- Windows 客户端支持 CH340/CH343 USB 串口识别、`#HELLO` / `#DEVICE` 握手、有线优先和断线后回退局域网，并可通过串口更新额度、状态、网速与显示设置。
- `0.4.5-sonic` 起，仅有周额度时隐藏不存在的 5 小时额度与重置提示，设备和 Windows 镜像保持一致；Windows 程序图标与项目图标统一。
- 固件 `0.4.7-sonic` 起支持 Wi-Fi 自动重连，可在设备网页设置重试间隔，手机连接配网热点期间暂停重试；`0.4.8-sonic` 新增「已启用总览（`summary`）」显示模式与 Gemini 额度解析，与原有模式并存。
- 可切换额度重置倒计时或具体日期时间，设置重启保留，也可在 USB 直连时关闭设备 Wi-Fi。
- 新增 Linux Bridge，支持 Docker 或原生部署、Codex / Claude / Gemini（Antigravity OAuth 登录与 Refresh Token 导入）额度查询、模块化概览与标签式数据源配置、Web 管理页登录密码保护（设备接口免验证）、Petdex 宠物上传、多设备配对与连接测试。
- 新增 [Xiaomi Watch 5 手表端](watch-app/README.md) `0.3.0`：多地址随 Wi-Fi 网段自动选址，支持单源宠物、双栏与「已启用总览」模式，覆盖 Claude / Codex / Gemini 三家额度，支持手表联网搜索并更换宠物。
- Linux Bridge 可为每台小屏幕分别配置显示模式（含 `summary` 已启用总览）、常规/关闭/夜间亮度与定时开关屏；还可配置 Codex 每日定时消息、手动发送及最近结果记录。
- 保留上游 Mac 桥接及设备端宠物、音乐、网速等能力；部分功能需要局域网 HTTP 连接。

## 项目截图

| 设备实际使用 | Windows 桥接客户端 |
|---|---|
| <img src="docs/images/working.jpg" width="440" alt="AI Mac 小屏幕实际使用演示"> | <img src="docs/screenshots/windows-client-usb-priority.png" width="440" alt="Windows 客户端 USB 有线优先托盘菜单"> |

Linux Bridge 的 Docker / 原生安装方式和网页控制台说明见 [Linux Bridge 使用文档](linux-app/README.md)。

## 已启用总览模式（v0.4.8-sonic 新增）

纯黑极简排版总览页，只展示已开启的数据源（支持 Claude / Codex / Gemini 1～3 家自适应布局），按 5 小时（如有）和周额度分别显示百分比、进度条与重置时间，不显示重复窗口，并与原有的单宠物、双栏、自动轮换模式并存。

| ESP8266 小屏幕（240×240） | Xiaomi Watch 5 圆屏（0.3.0） | Windows 桌面接收端（0.4.8-sonic） |
|---|---|---|
| <img src="docs/screenshots/esp8266-summary-0.4.8.png" width="260" alt="ESP8266 小屏幕已启用总览模式"> | <img src="docs/screenshots/watch-summary-0.3.0.png" width="260" alt="Xiaomi Watch 5 已启用总览模式"> | <img src="docs/screenshots/receiver-summary-0.4.8.png" width="260" alt="Windows 桌面接收端已启用总览模式"> |

切换方式：

- **ESP8266 小屏幕**：在 Linux Bridge 控制台的设备显示模式中选择「已启用总览」，或在设备自身管理网页的「显示模式」下拉框中切换。
- **Xiaomi Watch 5 手表端**：在表盘左右滑动即可在单源、双栏与「已启用总览」之间切换，也可在长按设置页中固定。
- **Windows 桌面接收端**：打开设置窗口，在「视图」中选择「已启用总览」，并可按需切换已使用量或剩余量。

## 功能

| | |
|---|---|
| <img src="docs/images/feature1.jpg" width="360" alt="AI 工作状态"> | **AI 工作状态与额度**<br>桌宠动起来 = AI 正在干活。方形进度环 + 大字显示 5 小时 / 周额度的真实用量；额度用满自动换成重置倒计时，等你审批时整圈边框红闪提醒。 |
| <img src="docs/images/feature2.jpg" width="360" alt="网速监视"> | **网速实时监视**<br>任务管理器风格的上下行曲线，56 秒滚动窗口，量程自动调整。 |
| <img src="docs/images/music.jpg" width="360" alt="音乐播放"> | **音乐播放显示**<br>专辑封面、歌名、歌手、进度条实时同步；音乐响起自动切入，停止自动切回。 |
| <img src="docs/images/feature3.jpg" width="360" alt="桌宠可换"> | **可换桌宠**<br>内置 [petdex.dev](https://petdex.dev) 画廊 3300+ 开源桌宠，也可上传任意 GIF，设备板上直接解码，无需重烧固件。 |

## 快速上手

需要的东西：一台「SD2 小电视」开发板（[开源硬件](https://oshwhub.com/q21182889/sd2)，也可[直接购买成品](https://mobile.yangkeduo.com/goods.html?ps=OuBjGMWE82)）、一根 USB **数据**线。

### 第 1 步 · 刷固件（约 30 秒）

用 Chrome / Edge 打开 **[mac.qust.me/#flash](https://mac.qust.me/#flash)**，USB 连接设备，点「连接设备并烧录」，选择串口等待完成即可，无需安装任何工具。

> 弹窗里看不到串口？Windows 需要装 [CH340 驱动](https://www.wch.cn/downloads/CH341SER_EXE.html)，Mac 系统自带无需安装；换根 USB 线（很多线只能充电）；更多排查见[官网 FAQ](https://mac.qust.me/#flash-faq)。
>
> 命令行党也可以用 esptool 把 [Releases](https://github.com/sonicmingit/esp8266-codex/releases/latest) 里的 `esp8266-ai-firmware-*.bin` 刷到 `0x0`。

### 第 2 步 · 配 WiFi

设备首次开机会开热点 **`AI-Clock-Setup`**：手机连上后自动弹出配网页（没弹就用浏览器打开 `192.168.4.1`），选择家里 WiFi、输入密码，完成。

`0.4.7-sonic` 固件会在已保存 WiFi 的情况下自动重试：开机时路由器还没启动，或使用中路由器暂时掉线，设备默认每 5 分钟尝试重新连接。可在配网热点首页的「WiFi 重连设置」，或联网后的设备管理网页修改间隔（30～86400 秒，300 秒为 5 分钟）；设置重启保留。手机等设备连接配网热点期间，自动重试暂停；离开热点后重新计时，连接成功后热点关闭。启用「USB 直连时关闭 Wi-Fi」并建立有线连接后，设备按该设置关闭 Wi-Fi，不再重试。

### 第 3 步 · 装桥接程序

`v0.4.8-sonic` 已同步发布新版固件、`AIClockWatch-0.3.0.apk` 和 `AIClockReceiver-0.4.8-sonic-Windows.exe`；Windows 托盘桥接程序继续使用 [v0.4.6-sonic](https://github.com/sonicmingit/esp8266-codex/releases/tag/v0.4.6-sonic) 的附件：

- **macOS**：从 `mac-app/` 源码运行或构建桥接程序。
- **Windows**：桥接端下载 `AIClockBridge-0.4.6-sonic-Windows-x64.exe`（USB 连接 SD2 时自动使用有线数据通道，未插线时使用局域网）；桌面独立浮窗下载 `AIClockReceiver-0.4.8-sonic-Windows.exe`。
- **Xiaomi Watch 5**：下载 `AIClockWatch-0.3.0.apk`，通过 ADB 安装到手表。
- **Linux**：按 [Linux Bridge 使用文档](linux-app/README.md) 使用 Docker 或原生方式部署；网页控制台支持配置 `AICLOCK_WEB_PASSWORD` 登录密码、管理设备、查看 Claude / Codex / Gemini 额度和配置定时消息。

Mac / Windows 桥接程序常驻菜单栏 / 托盘。Windows 会优先自动握手 USB 串口；未连接 USB 时，自动发现并配对同一局域网内的设备。Linux Bridge 通过网页控制台配对设备——到这里屏幕就活了。

日常使用都在托盘图标上：**左键**打开设备画面的实时镜像（底部有屏幕亮度滑条），**右键**是完整菜单（额度详情、屏幕切换、更换桌宠、音乐/网速页等）。
## 常见问题

- **屏幕边框红色闪烁**：设备连不上桥接程序——确认电脑端程序在运行、和设备在同一 WiFi。
- **额度一直显示 `-`**：本机没有登录过 Claude Code / Codex CLI，桥接程序读不到凭据。
- **想换桌宠**：右键托盘图标 → 「更换桌宠动画…」，挑一个点上传就行。
- **想看具体重置日期时间**：更新固件和桥接后，在设备设置网页的「额度重置时间」、Windows 托盘或 Linux 控制台的「重置时间显示」选择「具体日期时间」。5 小时和周额度均可查看，切回「倒计时」即可恢复剩余时长；设置重启保留，时区跟随桥接端。

## 开发

```
firmware/     ESP8266 固件（PlatformIO + Arduino，含板上 GIF 解码）
mac-app/      macOS 菜单栏桥接（Swift/SPM，零第三方依赖）
windows-app/  Windows 托盘桥接（C# / .NET 8 WinForms）
linux-app/    Linux 桥接与网页控制台（ASP.NET Core / Docker）
watch-app/    Xiaomi Watch 5 原生圆屏额度 APK（Java / Android SDK 命令行）
tools/        GIF → RGB565 内置精灵图转换脚本
docs/         开发文档（硬件引脚、HTTP API、架构细节）
```

```bash
cd firmware && pio run -t upload   # 固件：编译 + USB 烧录
cd mac-app && swift run            # Mac 桥接：本地跑起来
```

硬件引脚表、屏幕驱动的坑、设备 HTTP API、GIF 板上解码架构等细节见 **[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)**。

硬件、固件、软件全部开源，拿去改、拿去做、拿去卖都行。
