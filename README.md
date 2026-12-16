# IV-Lite

Windows x64 的原生图片查看器。运行下载的 IV-Lite.exe 安装到当前用户，再从开始菜单启动，WebP 和 AVIF 解码器已内置。适用于 Windows 10（1607 或更新版本）和 Windows 11。

[下载 IV-Lite](https://hughozean.github.io/IV-Lite/) · [发行版本与 SHA-256 校验值](https://github.com/HughOzean/IV-Lite/releases)

将图片拖入窗口，按 Ctrl+O 选择文件，或从资源管理器的“打开方式”选择 IV-Lite.exe。支持 JPEG（含 JFIF）、PNG、BMP、TIFF、ICO、GIF、WebP、AVIF，以及 GIF、WebP 和 AVIF 序列动画。

| 操作 | 效果 |
| --- | --- |
| ← / →，或鼠标后退 / 前进侧键 | 切换同文件夹图片，默认跟随资源管理器排序，首尾循环 |
| 滚轮 | 以鼠标位置为中心缩放，最高放大到原图的 3 倍 |
| ↑ | 100% 显示，拖动可查看其他区域 |
| “实际大小”按钮 | 在 100% 和适应窗口之间切换 |
| ↓ | 等比适应窗口，完整显示图片 |
| 播放 / 暂停 | 按设定的停留时间切换图片 |
| 设置 | 设置停留时间、全屏幻灯片、文件夹排序、界面颜色和文件关联 |

「遵守文件夹排序规则」默认开启。上一张、下一张和幻灯片会按 Windows 文件资源管理器中该文件夹的显示顺序切换。更改排序后，切回查看器即可刷新顺序。未显示的图片按文件名自然顺序排在末尾。关闭此选项、找不到对应的文件夹窗口或无法读取顺序时，使用文件名自然排序。

打开静态图和动态图时，能完整放进显示区域的图片按 100% 显示；宽或高超出显示区域时，等比缩小至整张可见。想把小图放大到适应窗口，可按 ↓，也可用滚轮逐步缩放。再次启动时会恢复上次窗口的最大化或普通状态。设置保存在当前 Windows 用户下，默认停留 3 秒、跟随系统主题，并在窗口内播放幻灯片。勾选「全屏幻灯片」后，播放时使用当前显示器，按 Esc 或空格停止并恢复原窗口。

在设置中勾选需要关联的扩展名，再打开 Windows 默认应用设置，选择 IV-Lite 并确认。可在 Windows 的「已安装的应用」中卸载。

## 更新

从 v1.2.0 起，查看器会在运行时每天后台检查一次 GitHub Releases 正式版。也可随时在设置中点「检查更新」。发现新版后确认安装，查看器会下载安装包、验证 SHA-256，然后启动安装并重新打开。v1.1.0 及更早的版本需先从下载页手动升级一次。

## 内存与加载

手动浏览时，查看器在后台预读同一文件夹的上一张和下一张；播放幻灯片时只预读下一张。高分辨率窗口会优先预读当前翻页方向，后台校验文件仍是同一版本后再显示。两个方向共用最多 32 MiB 的预览像素缓存，可用内存较少时会缩减缓存或跳过预读。当前显示的图片和解码器工作内存另计。

首张图解码和目录扫描在不同的后台线程进行。快速翻图会替换待处理任务。预览根据窗口尺寸、可用内存和像素预算解码。放大 JPEG、PNG 等静态图时，查看器按需读取当前视窗内的原始像素。平移期间先保留预览，再补上局部细节。动画逐帧合成并预取下一帧，循环时复用解码器。最小化窗口会暂停动画，恢复窗口后续播。AVIF 仍需 AV1 解码参考面，输入上限随可用内存调整，最高为 64 Mi 像素。极大且无法安全读取的 Windows 编码图片会尝试使用内嵌缩略图。损坏文件、超过解码器限额的文件或系统资源耗尽时，窗口会显示读取错误，仍可翻到下一张。

## 构建

使用 Visual Studio 2022 的 C++ 桌面工具和 Windows SDK、CMake 3.24+，Inno Setup 6，以及清单中固定版本的 vcpkg。在 PowerShell 中运行：

```powershell
cmake -S . -B build -A x64 "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static-release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
ISCC.exe /DAppVersion=1.5.0 installer/IV-Lite.iss
```

GitHub Actions 在 Windows 上构建安装包，实际安装后测试窗口、文件关联注册和卸载。版本标签通过测试后，工作流将安装包（IV-Lite.exe）、SHA-256 和第三方许可声明上传到 GitHub Releases，并部署下载页。
