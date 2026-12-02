# IV-Lite

Windows x64 的原生图片查看器。下载单个 EXE 即可运行，WebP 和 AVIF 解码器已内置。适用于 Windows 10（1607 或更新版本）和 Windows 11。

[下载 IV-Lite](https://hughozean.github.io/IV-Lite/) · [发行版本与 SHA-256 校验值](https://github.com/HughOzean/IV-Lite/releases)

将图片拖入窗口，按 Ctrl+O 选择文件，或从资源管理器的“打开方式”选择 IV-Lite.exe。支持 JPEG、PNG、BMP、TIFF、ICO、GIF、WebP、AVIF，以及 GIF、WebP 和 AVIF 序列动画。

| 操作 | 效果 |
| --- | --- |
| ← / → | 按文件名自然顺序切换同文件夹图片，首尾循环 |
| 滚轮 | 以鼠标位置为中心缩放，范围从适应窗口到原图的 3 倍 |
| ↑ 或“实际大小” | 100% 显示，拖动可查看其他区域 |
| ↓ | 等比适应窗口，完整显示图片 |
| 播放 / 暂停 | 按设定的停留时间切换图片 |
| 设置 | 选择 1、2、3、5、10 或 30 秒，或切换深色、浅色、跟随系统 |

打开图片时自动适应窗口。极小图片最多放大到 3 倍，仍有留白时居中显示。设置保存在当前 Windows 用户下，默认停留 3 秒并跟随系统主题。

## 内存与加载

首张图解码和目录扫描在不同的后台线程进行。快速翻图会替换待处理任务。预览根据窗口尺寸、可用内存和像素预算解码。放大 JPEG、PNG 等静态图时，查看器按需读取当前视窗内的原始像素。平移期间先保留预览，再补上局部细节。动画逐帧合成，预取下一帧。AVIF 仍需 AV1 解码参考面，输入上限随可用内存调整，最高为 64 Mi 像素。极大且无法安全读取的 Windows 编码图片会尝试使用内嵌缩略图。损坏文件、超过解码器限额的文件或系统资源耗尽时，窗口会显示读取错误，仍可翻到下一张。

## 构建

使用 Visual Studio 2022 的 C++ 桌面工具和 Windows SDK、CMake 3.24+，以及清单中固定版本的 vcpkg。在 PowerShell 中运行：

```powershell
cmake -S . -B build -A x64 "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static-release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
pwsh -File tests/window-check.ps1 -Exe build/Release/IV-Lite.exe -Fixtures tests/fixtures
```

GitHub Actions 在 Windows 上构建并测试独立 EXE。版本标签通过测试后，工作流将 EXE、SHA-256 和第三方许可声明上传到 GitHub Releases，并部署下载页。
