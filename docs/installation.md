# 安装到 niri

建议先用嵌套会话体验。它不修改当前桌面配置，也不占用当前会话的输入法席位：

```sh
make all build/demo-entry
bash demo/start.sh
```

## 安装包

在 [GitHub Releases](https://github.com/xieyh2002/link-input/releases) 下载对应安装包。在下载目录运行（文件名按下载的版本调整）：

Fedora 44（x86_64）：

```sh
sudo dnf install ./link-input-0.2.2-1.fc44.x86_64.rpm
systemctl --user daemon-reload
```

Debian 13（amd64）：

```sh
sudo apt install ./link-input_0.2.2_amd64.deb
systemctl --user daemon-reload
```

安装包提供 `/usr/bin/linkinput`、`linkinput-ibus.service` 和设置命令 `link-input`。它不会编辑 niri 配置或切换当前输入法。接着按下文[启用](#登录后启用)。

如果此前用源码安装过，niri 自启动和 `~/.config/systemd/user/linkinput-ibus.service` 可能仍指向旧二进制。切换到安装包前，先停止旧服务，备份并移开旧的用户服务文件，再重新加载用户服务并更新自启动路径。已有设置和词库继续使用。

在 Debian 13 上也可以自行打包：

```sh
sudo apt install build-essential pkg-config libwayland-dev libxkbcommon-dev \
  libcairo2-dev libpango1.0-dev libglib2.0-dev librime-dev libibus-1.0-dev \
  libx11-dev libxext-dev libxrender-dev libxrandr-dev
bash packaging/deb/build.sh 0.2.2
```

生成的安装包位于 `dist/`。

## 依赖

以下是 Fedora 上的示例。其他发行版需要对应的开发文件和运行库。

```sh
sudo dnf install gcc make pkgconf-pkg-config wayland-devel libxkbcommon-devel \
  cairo-devel pango-devel glib2-devel librime-devel brise \
  ibus ibus-devel libX11-devel libXext-devel libXrender-devel libXrandr-devel gtk4 gtk4-devel python3-gobject-base
# 可选：日文转换和彩色表情
sudo dnf install anthy-unicode google-noto-color-emoji-fonts
```

只构建核心程序时不需要 GTK 4 或 IBus 开发文件。日文转换优先使用 `libanthyinput-unicode.so.0`，也支持 Debian 13 的 `libanthyinput.so.0`。可用 `LINKINPUT_RIME_DATA` 指定 Rime 共享方案目录；全拼需要 `luna_pinyin_simp`，小鹤双拼需要 `double_pinyin_flypy` 及它们的词典。

## 从源码安装

在源码目录以普通用户身份运行：

```sh
make install
systemctl --user daemon-reload
```

默认安装到 `~/.local`，并写入用户级 IBus 兼容服务文件。此步骤不会编辑 niri 配置或立即切换输入法。需保证 `~/.local/bin` 在终端的 `PATH` 内。输入 `link` 或在应用菜单打开「link输入法设置」；`link 文件1 文件2` 仍转交给系统的硬链接命令。

## 登录后启用

备份现有 niri 配置，然后将以下条目合并到配置中。已有 `environment` 块时只合并键值。

```kdl
environment {
    GTK_IM_MODULE
    QT_IM_MODULE "ibus"
    XMODIFIERS "@im=ibus"
}

spawn-at-startup "sh" "-c" "exec \"$HOME/.local/bin/linkinput\""
spawn-at-startup "systemctl" "--user" "start" "linkinput-ibus.service"
```

若使用发行版安装包，把上面的第一条启动项替换为 `spawn-at-startup "/usr/bin/linkinput"`。

- 原生 Wayland 应用使用输入法协议。同一个 Wayland 席位只允许运行一个输入法，请停止会抢占该席位的其他输入法及其 niri 自启动项。
- IBus 兼容服务使用系统的 IBus 守护进程传递 Qt/XIM 输入。服务会尝试选择 link 输入法作为 IBus 当前引擎。若已经有 IBus 守护进程，它会复用；此时 XIM 是否可用取决于已有守护进程是否以 XIM 支持启动。
- XWayland GTK 应用若没有自动选择 IBus，可以用 `GTK_IM_MODULE=ibus` 单独启动该应用。原生 Wayland GTK 一般应保留原生输入路径，避免全局设置 `GTK_IM_MODULE=ibus`。
- 若使用 DMS（Dux Shell）的 Spotlight 启动器，在其用户服务单独取消 `QT_IM_MODULE`（`systemctl --user edit dms.service`，添加 `[Service]` 和 `UnsetEnvironment=QT_IM_MODULE`），再重启 `dms.service`。DMS 可走原生 Wayland，由 niri 将候选栏定位到启动器的光标旁；其他 Qt 应用仍可用 IBus。
- 检查并重新登录 niri，使应用读取新的输入法环境变量。已运行的应用需要重开。

## 更新和恢复

更新源码后重新运行 `make install`。当前会话可打开 `link`，点「保存并应用」，以重新连接两个输入接口。

若要恢复原输入法，先移除上面的 niri 启动项和环境变量改动，再恢复原来的输入法自启动并重新登录。用户设置和本地 Rime 词库不会被源码安装覆盖。

## 加装雾凇词库

雾凇词库支持从 v0.1.1 起提供。装好 Git 后，运行 `link --install-rime-ice`（系统级安装使用 `link-input --install-rime-ice`），再打开设置点「保存并应用」。程序从 [雾凇拼音 GitHub 仓库](https://github.com/iDvel/rime-ice) 下载固定版本的中文词库；全拼和小鹤双拼共用词库，保留已有的 Rime 用户学习数据。首次编译可能需要一段时间。Link 不会替换用户自行维护的 Rime 方案补丁。

运行 `link --disable-rime-ice`（或 `link-input --disable-rime-ice`）并重新应用设置，可恢复朙月拼音词库。已下载的词库会保留，方便再次启用。

## 拼音设置

打开 Link 设置，在「拼音」中可以编辑自定义短语、切换全拼自动纠错，并勾选需要的模糊音。点击「保存并应用」后生效。

**自定义短语**：每行先写短语，再用一个 Tab 分隔输入码。全拼和小鹤双拼都直接匹配键入的字母，完整匹配时优先显示短语。Wayland 和 IBus 共用一份短语；首次保存时会合并两边已有的条目。例如，以下两行分别为全拼和小鹤双拼的「项目地址」设置输入码：

```text
项目地址	xiangmudizhi
项目地址	xlmudivi
```

**自动纠错和模糊音**只适用于默认全拼，且默认关闭。也可手动编辑 `${XDG_CONFIG_HOME:-~/.config}/link-input/pinyin.ini`：

```ini
[Pinyin]
correction=true
fuzzy=zh/z,en/eng
```

纠错会为常见字母错序补充候选（例如 `yign` 可找到 `ying` 的候选），候选仍需手动确认。模糊音按组双向匹配，可用逗号选择 `zh/z`、`ch/c`、`sh/s`、`n/l`、`en/eng`、`in/ing`；开启后，Rime 的首选词可能变化。用 `correction=false` 或清空对应的 `fuzzy` 值即可关闭。

改完后，在 Link 设置中点击「保存并应用」以重新加载输入法。若某套方案已有自行维护的 `*.custom.yaml`，Link 会保留该补丁，该方案的实验配置需自行合并。

## 数据位置

- 设置：`${XDG_CONFIG_HOME:-~/.config}/link-input/settings.ini`
- 原生 Wayland 的 Rime 数据：`${XDG_DATA_HOME:-~/.local/share}/linkinput/rime`
- IBus 的 Rime 数据：`${XDG_DATA_HOME:-~/.local/share}/linkinput/rime-ibus`

项目安装使用 `linkinput` 作为内部程序名和引擎 ID。两条路径目前各自保存 Rime 学习数据。自定义 Rime 文件由用户保管；安装不会改写不属于 link 管理的默认 Rime 配置。

## KDE Plasma Wayland

KWin 6 使用独立的原生输入法程序，并通过 XIM 为需要该接口的 XWayland 应用提供兼容路径。两个程序共用 Link 设置和候选栏。源码构建另需 `xcb-imdkit` 和 `xcb-util` 的开发文件，以及上文列出的 X11 开发依赖。运行需要 Plasma 6 的 `kreadconfig6` 和 `kwriteconfig6`。

```sh
make kde
make install-kde
```

`make kde` 生成 `build/linkinput-kwin` 和 `build/linkinput-xim`。`make install-kde` 默认把程序和 KDE 的设置应用脚本放到 `~/.local/libexec/link-input/`，并安装虚拟键盘桌面入口和 `link-xim.service`。可以用 `DESTDIR` 暂存验证。安装目标保留现有配置文件，服务的选择和启用由桌面会话管理。

- 在 Plasma 系统设置的「虚拟键盘」中选择「Link 输入法」。已有同名桌面入口的会话可保留原选择。
- 启用独立 XIM 时使用 `link-xim.service`。XWayland 客户端须在启动时得到 `XMODIFIERS=@im=link`，并选用其支持的 XIM 输入模块。Qt Wayland 和 GTK Wayland 客户端继续走 KWin 原生输入法。
- 点 Link 设置的「保存并应用」会让 KWin 重新启动已选中的 Link 输入法，并重新启动正在运行的 XIM 服务。应用失败时设置依然保存在配置文件中。
- KWin 使用 `linkinput/rime`，XIM 通过用户服务的 `LINKINPUT_XIM_DATA_DIR` 使用 `~/.local/share/link-input-x11/linkinput/rime-xim`，设置入口和共享短语遵循会话的 `XDG_DATA_HOME`。已存在的词库、短语文件及符号链接会继续使用。旧配置显式设置 `skin=capsule` 时会选用新版「简约悬浮」，其余旧配置默认使用原有样式。
