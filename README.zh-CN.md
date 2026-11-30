<div align="center">
  <img src="assets/NX-torrent-player-banner.png" alt="NX Torrent Player" width="640">

  # NX Torrent Player

  **面向 Nintendo Switch 的流媒体播放器：边获取种子数据，边播放视频**

  *TMDB 影视目录、Stremio、Jackett、TorrServer、书签与观看记录*

  [![下载最新版本](https://img.shields.io/github/v/release/Langegen/NX-torrent-player?label=%E4%B8%8B%E8%BD%BD%E6%9C%80%E6%96%B0%E7%89%88%E6%9C%AC)](https://github.com/Langegen/NX-torrent-player/releases)
  [![许可证](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)
  [![平台](https://img.shields.io/badge/Platform-Nintendo_Switch-red.svg)](https://www.nintendo.com/)
  [![上游项目](https://img.shields.io/badge/Forked_From-shodowlo%2FNX--torrent--player-green.svg)](https://github.com/shodowlo/NX-torrent-player)

  [Русский](README.md) • [English](README.en.md) • **简体中文** • [更新日志（英文）](CHANGELOG.en.md)
</div>

---

> [!NOTE]
> 本项目是 [shodow（@shodowlo）](https://github.com/shodowlo) 创建的 [NX-torrent-player](https://github.com/shodowlo/NX-torrent-player) 的独立延续版本，由 [Langegen](https://github.com/Langegen) 维护。感谢原作者创作了项目的初始版本、种子流媒体播放引擎和 Switch 风格界面。

## 项目简介

NX Torrent Player 是一个面向 Nintendo Switch 自制系统的播放器。内置 BitTorrent 引擎会按播放需要获取文件片段，因此通常不必等待整个视频下载完成即可开始播放；实际启动速度取决于种子可用性、网络状况和缓冲设置。

你可以从 TMDB 影视目录中浏览电影、剧集和动画，也可以连接 Stremio 账号及其插件、Jackett 索引器、TorrServer，或打开本地 `.torrent` 文件、磁力链接和直连媒体地址。界面使用 Borealis，支持 Switch 手柄、触屏以及键盘或 USB 遥控器。

本仓库还包含 [Android / Android TV 客户端](android/README.md)和 [LG webOS 客户端](webos/README.md)；各平台的安装与构建方式请参阅对应说明。

本文档为简体中文；应用界面目前提供英语、法语和俄语，自动语言模式会优先使用受支持的系统语言，否则回退到英语。

> [!IMPORTANT]
> 请仅播放你有权访问和使用的内容。TMDB、Stremio、Jackett 等服务均由各自权利人提供；本项目与 Stremio、Jackett 无隶属关系，也未获 TMDB 认可或认证。

## 主要功能

### 影视目录与资料库

- 首页提供继续观看、热门和高评分内容等栏目，并可按电影、剧集、动画分类浏览和搜索。
- 影片与剧集页面展示简介、评分、演员、季节和分集等信息；TMDB 数据会缓存在本地，网络不可用时可使用已有缓存。
- 收藏夹支持“在看”“计划观看”“已看”和“已弃看”等状态；观看进度按影片或剧集记录，不依赖某个特定视频文件。
- 观看历史可用于回到影片页面或从上次播放位置继续。

### 内容来源

- **Jackett**：通过你配置的 Jackett 或兼容的 Jacred 服务搜索索引器。
- **Stremio**：登录后浏览账号资料库、目录和已配置插件提供的来源。
- **在线插件**：可配置 Lampa/Lampac 服务或 NX Online Plugin。
- **本地来源**：打开 SD 卡上的 `.torrent` 文件，或添加磁力链接。
- **直连与 TorrServer**：播放插件提供的 HTTP(S) 视频地址，或将种子交给局域网内的 TorrServer 处理。
- 来源列表会解析画质、编码、音轨和集数等名称信息，并提供筛选与排序选项。网络和来源质量会影响实际播放效果。

### 边获取边播放

- 内置 BitTorrent 引擎支持 DHT、PEX、µTP、UPnP 和磁力链接元数据获取，并为播放顺序调度数据片段。
- 可从种子文件中选择要播放的视频；剧集合集可直接选择分集。
- 播放器支持暂停、跳转、选集、音轨与字幕选择、字幕大小和延迟调整，以及画面比例设置。
- 可使用手柄、触屏、键盘或 USB 遥控器操作。播放器还提供音量、播放速度、画面校准和实时传输统计。
- 缓冲大小可在设置中调整。种子没有足够可用节点或网络速度不足时，播放可能等待或卡顿。

### 书签、历史与同步

- 书签和观看历史保存在本机，并可通过 Google Drive 或 WebDAV 同步到其他客户端。
- 可选择自动同步，也可在应用内手动同步。
- TMDB 页面、封面及部分种子元数据会缓存，以减少重复网络请求。

### 网络与维护

- 支持 HTTP 或 SOCKS 代理；访问局域网中的 Jackett、TorrServer 等服务时会直接连接。
- 可在应用内检查并安装项目发布的更新。
- Switch 版本的日志默认关闭；遇到问题时可在“设置 → 关于”中启用日志并重现问题。

## 截图

<table>
  <tr>
    <td width="50%"><img src="assets/image1.webp" alt="本地 Torrent 与磁力链接" width="100%"><br><em>本地 Torrent 与磁力链接</em></td>
    <td width="50%"><img src="assets/image2.webp" alt="Stremio 资料库" width="100%"><br><em>Stremio 目录与资料库</em></td>
  </tr>
  <tr>
    <td width="50%"><img src="assets/image4.webp" alt="选择视频文件或剧集" width="100%"><br><em>选择文件或剧集</em></td>
    <td width="50%"><img src="assets/image3.webp" alt="播放器与音轨字幕设置" width="100%"><br><em>播放器与音轨、字幕选项</em></td>
  </tr>
</table>

## 安装

### Nintendo Switch

需要一台运行 **Atmosphère** 自制系统的 Nintendo Switch，并连接网络。

1. 从[最新发布版本](https://github.com/Langegen/NX-torrent-player/releases)下载 `NX-torrent-player.nro`。
2. 将文件复制到 microSD 卡：

   ```text
   sdmc:/switch/NX-torrent-player/NX-torrent-player.nro
   ```

3. 建议通过 **Title Override** 启动 Homebrew Menu：按住手柄上的 `R`，同时从主菜单启动一款已安装的游戏，再打开 NX Torrent Player。Album/Applet Mode 可用内存较少，播放或缓存大文件时更容易遇到内存不足。
4. 首次使用时，可按提示配置 Jackett；也可以稍后登录 Stremio，或在设置中添加在线插件。

应用数据保存在 `sdmc:/switch/NX-torrent-player/`。本地种子目录为：

```text
sdmc:/switch/NX-torrent-player/torrents/
```

磁力链接可在应用“本地”页面添加，也可每行一条写入：

```text
sdmc:/switch/NX-torrent-player/torrents/magnet.txt
```

### Android / Android TV

请查看 [Android 客户端说明](android/README.md)，了解设备要求、APK 安装和从源码构建。

### LG webOS

请查看 [webOS 客户端说明](webos/README.md)，了解浏览器预览、`.ipk` 打包和电视安装方法。

## 快速配置

- **Jackett**：在“设置 → Jackett”填写服务器地址（例如 `http://192.168.1.100:9117`）及可选 API Key。也支持 Jacred 服务。
- **Stremio**：在 Stremio 页面登录账号，即可访问该账号可用的资料库、目录和插件。
- **TorrServer / 代理**：在“设置 → 网络”填写 TorrServer 地址，或设置 HTTP/SOCKS 代理。
- **在线插件**：在“设置 → 在线插件”添加 Lampa/Lampac 服务地址或 NX 插件 URL；若服务需要令牌，请按服务端配置填写。仓库提供 [NX 在线插件模板与协议说明](tools/online-plugin/README.md)。
- **云同步**：在“设置 → 云同步”选择 Google Drive 或 WebDAV，并完成对应账号与服务配置。
- **TMDB**：若目录无法加载，请检查网络和“设置 → 网络 → TMDB”中的相关选项。俄语界面默认启用内置 TMDB 代理；也可配置自己的代理。

## Nintendo Switch 操作

具体操作会随当前页面变化。常用按键如下：

| 按键 | 常用操作 |
| :---: | :--- |
| **A** | 确认、打开影片或开始播放 |
| **B** | 返回；播放时先隐藏控制栏，再次按下可退出播放器 |
| **Y** | 在影片卡片中加入书签；播放时锁定控制栏 |
| **X** | 打开影片或剧集的来源列表；在来源列表中切换排序 |
| **L / R** | 切换季；在 Stremio 页面切换栏目；播放时调整速度 |
| **ZL** | 打开当前季的分集列表 |
| **ZR / −** | 查看引擎和传输统计 |
| **方向键 / 摇杆** | 导航；播放时可移动控制栏或跳转进度 |
| **触屏** | 点击选择、滑动浏览；在播放进度条上点击或拖动 |

键盘或 USB 遥控器也可使用方向键、Enter、Esc 和空格等按键操作。

## 常见问题

- **HTTPS 连接或证书校验失败**：检查 Switch 的日期和时间，然后重试。
- **视频缓冲或播放卡顿**：在播放器按 `ZR` 查看节点与速度；可尝试选择节点更多的来源，或增大缓冲设置。
- **应用启动或播放时内存不足**：使用 Title Override 启动 Homebrew Menu，避免通过 Album/Applet Mode 运行。
- **需要提供日志**：在“设置 → 关于”启用日志，重启应用并重现问题。日志位于 `sdmc:/switch/NX-torrent-player/nx-torrent-player.log`。
- **TMDB 目录打不开**：确认网络可访问 TMDB，并检查“设置 → 网络 → TMDB”配置。

## 从源码构建

### 构建 Nintendo Switch 版本

最简便的方式是使用 devkitPro 官方 Docker 镜像。以下命令会把构建缓存保存在名为 `st_build` 的 Docker 卷中：

```sh
# 首次构建：配置项目
docker run --rm -v st_build:/build -v "$PWD":/project -w /build \
    devkitpro/devkita64:latest sh -c "cmake /project"

# 构建 NRO
docker run --rm -v st_build:/build -v "$PWD":/project -w /build \
    devkitpro/devkita64:latest \
    sh -c "cmake --build . --target NX-torrent-player.nro"

# 将产物复制回项目目录
docker run --rm -v st_build:/build -v "$PWD":/project \
    devkitpro/devkita64:latest \
    sh -c "cp /build/NX-torrent-player.nro /project/"
```

Windows 的 Git Bash 或 MSYS2 环境中，可在 Docker 命令前加上 `MSYS_NO_PATHCONV=1`，避免 MSYS 改写容器路径。也可以安装 devkitPro 和项目需要的 Switch portlibs，再使用 CMake 构建；详细依赖见 [CMakeLists.txt](CMakeLists.txt) 与 [CI 构建工作流](.github/workflows/build.yml)。

### 运行离线测试

离线测试需要 C/C++ 编译器和 libcurl 开发头文件；测试使用本地模拟节点，不需要连接真实 Torrent 网络：

```sh
sh pctest/run_tests.sh
```

## 致谢

- [shodow（@shodowlo）](https://github.com/shodowlo)：原始 NX Torrent Player 的作者。
- [TorrentShopNX](https://github.com/Langegen/TorrentShopNX)：本项目种子引擎的相关上游来源。
- [Lampa](https://github.com/yumata/lampa)：影视首页、详情页和播放器界面的设计参考。
- [Borealis](https://github.com/xfangfang/borealis)：Switch 风格界面框架。
- [mpv](https://mpv.io/) 与 [FFmpeg](https://ffmpeg.org/)：媒体播放组件。
- [libutp](https://github.com/bittorrent/libutp)：µTP 协议实现。
- [TMDB](https://www.themoviedb.org/)：影视目录与描述。本产品使用 TMDB API，但未获 TMDB 认可或认证。
- [Stremio](https://www.stremio.com/) 与 [Jackett](https://github.com/Jackett/Jackett)：可选的目录或来源服务；本项目与两者无隶属关系。
- [devkitPro](https://devkitpro.org/) 与 [libnx](https://github.com/switchbrew/libnx)：Switch 工具链和系统库。

## 许可证

本项目采用 [Apache License 2.0](LICENSE)。原始代码版权归原作者所有；本分支的修改版权归其相应贡献者所有。详情请参阅许可证文件。
