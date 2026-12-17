# 第三方组件

- `protocol/input-method-unstable-v2.xml` 与 `protocol/virtual-keyboard-unstable-v1.xml` 来自 [wlroots 协议目录](https://github.com/swaywm/wlroots/tree/master/protocol)。文件开头保留了各自的版权与许可声明。
- `protocol/input-method-unstable-v1.xml`、`protocol/fractional-scale-v1.xml` 和 `protocol/viewporter.xml` 来自 [wayland-protocols](https://gitlab.freedesktop.org/wayland/wayland-protocols)，保留各自的版权与许可声明。
- KDE 的 XIM 路径通过系统 [xcb-imdkit](https://github.com/fcitx/xcb-imdkit) 运行库提供。
- link输入法通过系统运行库使用 [Rime](https://github.com/rime/librime)、[Anthy Unicode](https://github.com/fujiwarat/anthy-unicode)、[IBus](https://github.com/ibus/ibus)、[Wayland](https://wayland.freedesktop.org/) 和其他系统组件。仓库不附带这些运行库或系统词库。
- 候选栏截图使用系统已安装的字体。仓库不附带字体文件。
