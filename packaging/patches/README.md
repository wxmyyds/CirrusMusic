# 跨平台应用补丁

本目录保存 Linux、Windows、macOS 共用的应用构建补丁。补丁在构建准备阶段应用；仓库中的 `ui/`、`src/` 保留原有源码。发行版专用补丁仍分别放在 `packaging/linux/debian/patches/` 和 `packaging/linux/fedora/patches/`。

## 0001-cirrus-curve-text.patch

**用途：避免新文字出现时，Qt Quick 距离场字形缓存扩容引起的整块内存清零和复制开销。**

Qt Quick 默认把距离场字形放进纹理缓存。在已观察到的 Arch Linux 卡顿中，切换歌单、设置、媒体库等页面时，即使只新增少量字形，也会在缓存扩容路径产生很长的 CPU 清零、复制操作；改用 Vulkan 仍能复现这条共享路径的卡顿。

补丁在应用入口、任何 QML 文字创建之前，统一设置：

```cpp
QQuickWindow::setTextRenderType(QQuickWindow::CurveTextRendering);
```

这样普通界面文字和歌词默认使用 Qt 的曲线文字渲染，避开上述距离场字形图集路径。用户选择的字体、字体回退和文字排版仍由 Qt 处理；图标控件现有的 `Text.NativeRendering` 显式设置继续生效。启动日志的 `app.platform` 增加 `text_render_type`，曲线模式对应 Qt 枚举值 `2`，用于核对实际默认模式。

此 API 从 Qt 6.7 起提供，覆盖公共主线和 Debian Qt 6.8 构建。各平台使用同一份补丁；Debian Qt 兼容、Fedora E-AC-3 补丁随后单独应用。

这是应用的渲染策略调整，不是对 Qt 缓存分配器的修复，也不保证消除所有长帧。曲线渲染在持续绘制时可能有更高的 CPU/GPU 开销。前期 Arch 诊断包已得到页面操作基本顺畅、文字正常的用户反馈；Windows/macOS、持续滚动和歌词动画的实际表现仍需各自运行验证。编译成功与离屏测试通过不能替代这些验证。

后续 Qt 如果修复了距离场缓存扩容问题，应以实际测量结果重新评估是否移除此补丁，不按 Qt 版本号猜测已经修复。
