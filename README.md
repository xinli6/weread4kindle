# 微信读书 for Kindle (`weread4kindle`)

专为**越狱 Kindle**从零开发的原生 C++17 微信读书客户端，**单一安装包通吃全系主流机型**：
- **Kindle Voyage**（`1072×1448`，支持压感物理翻页键）
- **Kindle 2024 / KT6**（`1072×1448`，MTK `hwtcon` 驱动）
- **Kindle Paperwhite 5 (PW5)**（`1236×1648`，MTK `hwtcon` 驱动）
- **Kindle Scribe 2022**（`1860×2480`，MTK `hwtcon` 驱动，10.2 寸自动 4×4 大屏书架与 18 行目录）
- 同时兼容 Paperwhite 4（Rex）、Oasis 2/3（Zelda）等 i.MX 机型

直接驱动 `/dev/fb0`（自动探测 MTK `hwtcon` / Zelda / Rex / i.MX6SL `mxcfb`）与 Linux `evdev`，无任何第三方运行环境依赖，单二进制 ~2 MB，冷启动极快、省电流畅。

## 核心功能

- **极简原生墨水屏体验**：纯黑高对比字体渲染（E-Ink 墨黑度伽马增强）、局部/全刷自动调度、防残影与防触控穿透。
- **实体按键与前光调节**：原生支持 Kindle Voyage 侧边压感翻页键（PagePress）与防边缘误触区，阅读菜单内实时调节前光亮度。
- **阅读进度与时长双向同步**：微信扫码登录，自动续期会话，记录真实活跃阅读时长并与微信读书云端双向同步（支持离线队列）。
- **书籍封面锁屏壁纸**：阅读中按电源键自动以当前书籍高清封面（无白边全铺满）作为锁屏壁纸，同时暂停计时、同步进度并关闭前光；再次按电源键秒唤醒。
- **富文本与插图阅读**：支持正文行内粗体混排、章节标题自动去重、16 阶墨水屏抖动插图显示；**点击正文插图可全屏查看大图并支持旋转 90°**。
- **官方字体在线下载**：阅读菜单内直接预览并一键下载应用微信读书官方 28 款正版字体，同时兼容 `/mnt/us/fonts` 本地字体。
- **后台静默整本下载**：点击「下载整本」后台自动缓存全书章节与插图，底部状态栏静默显示进度，书架封面自动标注「已下载」角标。
- **书城搜索与离线谷歌拼音**：内置 AOSP 谷歌拼音输入法（支持整句连拼与简拼），支持搜索微信读书书城并一键加入书架。
- **「我的」个人中心**：书架顶部一键进入，展示微信头像、昵称、阅读统计（藏书/已读完/在读/已离线/本次时长）并支持一键退出登录切换账号。

---

## 极简安装方法（3 步上手）

> 前置条件：Kindle 已越狱，并安装了 **Scriptlet / SH_Integration**（支持在书库直接点击 `.sh` 启动）或 **KUAL**。

1. **下载安装包**  
   前往右侧 [**Releases**](https://github.com/xinli6/weread4kindle/releases) 页面，下载最新版的 `weread4kindle-v2.0.0-kindle-universal.zip` 并解压。
2. **复制到 Kindle 根目录**  
   用数据线将 Kindle 连接电脑（Kindle 2024 / PW5 / Scribe 2022 等 MTP 机型在 macOS 可用官方「USB File Manager」或「Android File Transfer」），把解压得到的 `extensions` 和 `documents` 两个文件夹**合并复制到 Kindle 根目录**（合并文件夹，不会覆盖你原有的书籍或其他插件）。
3. **打开使用**  
   安全弹出并拔掉数据线：
   - **方式 A（推荐）**：直接在 Kindle 书库点击 **「微信读书」** 图标启动。
   - **方式 B**：打开 **KUAL → 微信读书 → 启动微信读书**。
   - 首次启动后用手机微信扫码登录即可开始阅读。

### 卸载方法

连接电脑，删除以下文件/文件夹即可完全卸载（不影响系统与 `fonts` 字体目录）：
- `extensions/weread4kindle/`
- `weread4kindle/`（本地缓存与配置目录）
- `documents/微信读书.sh` 与 `documents/微信读书.sh.sdr/`（如有）

---

## 从源码编译（开发者）

### 1. macOS / Linux 本地编译与单元测试

```bash
make all
```

### 2. Docker 一键交叉编译 Kindle Voyage 静态包

```bash
make package
```

生成的独立静态 ARMv7（`arm-linux-musleabi`）运行包位于 `dist/weread4kindle/`。

### 3. 一键 USB / SSH 部署到 Kindle

```bash
./scripts/deploy_kindle.sh
```

- 插入 Kindle USB 磁盘（macOS `/Volumes/Kindle`）时自动通过 USB 部署。
- 未插 USB 时可通过 SSH 部署（默认 `root@192.168.15.244`，可用 `KINDLE_HOST=<ip>` 指定 Wi-Fi IP）。

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。内置拼音词库与引擎源自 AOSP `libgooglepinyin`（Apache-2.0），图片解码使用 `stb_image.h`（MIT/Public Domain）。
