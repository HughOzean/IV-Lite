[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Exe,
    [Parameter(Mandatory)][string] $Fixtures
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# Use HWND-targeted messages so navigation does not depend on the foreground window,
# a screen capture, or sending keystrokes to the runner's desktop.
Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading.Tasks;

public static class IvWindowCheck {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string name, string text);
    [DllImport("user32.dll")]
    static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);
    [DllImport("user32.dll", SetLastError = true)]
    static extern bool PostMessage(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr SendMessageTimeout(IntPtr window, uint message, IntPtr wParam,
        StringBuilder lParam, uint flags, uint timeout, out IntPtr result);
    [DllImport("user32.dll")]
    public static extern IntPtr GetDlgItem(IntPtr window, int id);

    public static IntPtr Find(uint processId) {
        IntPtr h = IntPtr.Zero;
        while ((h = FindWindowEx(IntPtr.Zero, h, "IVLiteViewer", null)) != IntPtr.Zero) {
            uint owner;
            GetWindowThreadProcessId(h, out owner);
            if (owner == processId) return h;
        }
        return IntPtr.Zero;
    }

    public static string Text(IntPtr h) {
        var value = new StringBuilder(256);
        IntPtr result;
        if (SendMessageTimeout(h, 0x000D /* WM_GETTEXT */, (IntPtr)value.Capacity,
                value, 2 /* SMTO_ABORTIFHUNG */, 2000, out result) == IntPtr.Zero)
            throw new Win32Exception(Marshal.GetLastWin32Error(), "Window failed to return its caption.");
        return value.ToString();
    }

    public static void Post(IntPtr h, uint message, int value) {
        if (!PostMessage(h, message, (IntPtr)value, IntPtr.Zero))
            throw new Win32Exception(Marshal.GetLastWin32Error());
    }

    [StructLayout(LayoutKind.Sequential)]
    struct Rect { public int left, top, right, bottom; }
    [StructLayout(LayoutKind.Sequential)]
    struct BitmapInfo {
        public uint size;
        public int width, height;
        public ushort planes, bitCount;
        public uint compression, imageSize;
        public int xPixelsPerMeter, yPixelsPerMeter;
        public uint colorsUsed, colorsImportant;
    }

    [DllImport("user32.dll")]
    static extern bool GetClientRect(IntPtr h, out Rect rect);
    [DllImport("user32.dll")]
    static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
    [DllImport("user32.dll")]
    static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
    [DllImport("gdi32.dll")]
    static extern IntPtr CreateCompatibleDC(IntPtr dc);
    [DllImport("gdi32.dll")]
    static extern IntPtr CreateDIBSection(IntPtr dc, ref BitmapInfo info, uint usage,
        out IntPtr pixels, IntPtr section, uint offset);
    [DllImport("gdi32.dll")]
    static extern IntPtr SelectObject(IntPtr dc, IntPtr obj);
    [DllImport("gdi32.dll")]
    static extern bool DeleteObject(IntPtr obj);
    [DllImport("gdi32.dll")]
    static extern bool DeleteDC(IntPtr dc);
    [DllImport("gdi32.dll")]
    static extern bool GdiFlush();

    static bool IsFixtureColor(int pixel, int rgb) {
        for (int shift = 0; shift <= 16; shift += 8) {
            if (Math.Abs(((pixel >> shift) & 255) - ((rgb >> shift) & 255)) > 12) return false;
        }
        return true;
    }

    static int RenderedWidth(IntPtr h, int rgb) {
        // Match the viewer's physical pixels even when the runner uses display scaling.
        var previousDpi = SetThreadDpiAwarenessContext((IntPtr)(-4));
        IntPtr dc = IntPtr.Zero, bitmap = IntPtr.Zero, old = IntPtr.Zero;
        try {
            Rect r;
            if (!GetClientRect(h, out r) || r.right < 1 || r.bottom < 1) return 0;
            dc = CreateCompatibleDC(IntPtr.Zero);
            var info = new BitmapInfo {
                size = (uint)Marshal.SizeOf(typeof(BitmapInfo)), width = r.right, height = -r.bottom,
                planes = 1, bitCount = 32
            };
            IntPtr pixels;
            bitmap = CreateDIBSection(dc, ref info, 0, out pixels, IntPtr.Zero, 0);
            if (dc == IntPtr.Zero || bitmap == IntPtr.Zero) throw new Exception("Cannot allocate client bitmap.");
            old = SelectObject(dc, bitmap);
            if (!PrintWindow(h, dc, 1 /* PW_CLIENTONLY */)) throw new Exception("PrintWindow failed.");
            GdiFlush();

            // Find the fixture's longest run at the horizontal center, then measure its
            // width halfway down that run. This is independent of toolbar size and DPI.
            int longest = 0, midY = 0, run = 0;
            for (int y = 0; y < r.bottom; y++) {
                int pixel = Marshal.ReadInt32(pixels, checked((y * r.right + r.right / 2) * 4));
                run = IsFixtureColor(pixel, rgb) ? run + 1 : 0;
                if (run > longest) { longest = run; midY = y - run / 2; }
            }
            if (longest < 3) return 0;
            var row = new int[r.right];
            Marshal.Copy(IntPtr.Add(pixels, checked(midY * r.right * 4)), row, 0, row.Length);
            int width = 0;
            for (int x = 0; x < row.Length; x++) if (IsFixtureColor(row[x], rgb)) width++;
            return width;
        } finally {
            if (old != IntPtr.Zero) SelectObject(dc, old);
            if (bitmap != IntPtr.Zero) DeleteObject(bitmap);
            if (dc != IntPtr.Zero) DeleteDC(dc);
            if (previousDpi != IntPtr.Zero) SetThreadDpiAwarenessContext(previousDpi);
        }
    }

    public static int PixelWidth(IntPtr h, int rgb) {
        // PrintWindow is synchronous. Bound the probe so an unresponsive viewer fails CI.
        var capture = Task.Run(() => RenderedWidth(h, rgb));
        if (!capture.Wait(5000)) throw new TimeoutException("Viewer timed out rendering its client area.");
        return capture.Result;
    }

    [StructLayout(LayoutKind.Sequential)]
    struct GuiInfo {
        public uint size, flags;
        public IntPtr active, focus, capture, menuOwner, moveSize, caret;
        public Rect caretRect;
    }
    [DllImport("user32.dll")]
    static extern bool GetGUIThreadInfo(uint threadId, ref GuiInfo info);

    public static bool MenuOpen(IntPtr h) {
        var info = new GuiInfo();
        info.size = (uint)Marshal.SizeOf(typeof(GuiInfo));
        uint pid;
        uint thread = GetWindowThreadProcessId(h, out pid);
        return thread != 0 && GetGUIThreadInfo(thread, ref info)
            && info.menuOwner == h && (info.flags & (4 | 16)) != 0;
    }
}
'@

function Wait-For([string] $Description, [scriptblock] $Condition, [int] $TimeoutMs = 10000) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    do {
        if ($process.HasExited) { throw "Viewer exited with code $($process.ExitCode) while waiting for $Description." }
        if (& $Condition) { return }
        Start-Sleep -Milliseconds 30
    } while ($watch.ElapsedMilliseconds -lt $TimeoutMs)
    throw "Timed out waiting for $Description."
}
function Wait-Title([string] $Name, [int] $TimeoutMs = 10000) {
    $expected = "$Name | IV-Lite"
    Wait-For $expected { [IvWindowCheck]::Text($window) -ceq $expected } $TimeoutMs
}
function Wait-RedWidth([int] $Width, [string] $State) {
    Wait-For "$State (red PNG width $Width pixels)" {
        [Math]::Abs([IvWindowCheck]::PixelWidth($window, 0xEC2143) - $Width) -le 2
    }
}
function Press-Key([int] $Key) {
    [IvWindowCheck]::Post($window, 0x0100, $Key) # WM_KEYDOWN
    [IvWindowCheck]::Post($window, 0x0101, $Key) # WM_KEYUP
}
function Click-Control([int] $Id) {
    [IvWindowCheck]::Post($controls[$Id], 0x00F5, 0) # BM_CLICK
}

$sourceExe = (Resolve-Path -LiteralPath $Exe).Path
$sourceFixtures = (Resolve-Path -LiteralPath $Fixtures).Path
$area = [IO.Directory]::CreateTempSubdirectory('IV-Lite-check-').FullName
$process = $null
try {
    $app = Join-Path $area 'IV-Lite.exe'
    Copy-Item -LiteralPath $sourceExe -Destination $app
    $album = (New-Item -ItemType Directory -Path (Join-Path $area 'sample album')).FullName
    Copy-Item (Join-Path $sourceFixtures 'still.png') (Join-Path $album '1.png')
    Copy-Item (Join-Path $sourceFixtures 'motion.webp') (Join-Path $album '2.webp')
    Copy-Item (Join-Path $sourceFixtures 'still.avif') (Join-Path $album '10.avif')

    Copy-Item (Join-Path $sourceFixtures 'large.jpg') (Join-Path $album '11.jpg')

    $start = [Diagnostics.ProcessStartInfo]::new()
    $start.FileName = $app
    $start.WorkingDirectory = $area
    $start.UseShellExecute = $false
    $start.ArgumentList.Add((Join-Path $album '11.jpg'))
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $process = [Diagnostics.Process]::Start($start)
    Wait-For 'main window' { [IvWindowCheck]::Find($process.Id) -ne [IntPtr]::Zero } 15000
    $window = [IvWindowCheck]::Find($process.Id)
    Wait-Title '11.jpg'
    $initialTitleMs = $timer.ElapsedMilliseconds
    Wait-For 'rendered 8192 x 4096 JPEG preview' { [IvWindowCheck]::PixelWidth($window, 0x4693FD) -gt 100 }
    $firstFrameMs = $timer.ElapsedMilliseconds

    $controls = @{}
    foreach ($id in 201..205) {
        $control = [IvWindowCheck]::GetDlgItem($window, $id)
        if ($control -eq [IntPtr]::Zero -or -not [IvWindowCheck]::Text($control)) {
            throw "Toolbar control $id is missing or unlabeled."
        }
        $controls[$id] = $control
    }
    Press-Key 0x27 # Wrap from the last natural-sort entry to the first.
    Wait-Title '1.png'
    Wait-RedWidth 96 'initial fit'
    Press-Key 0x26 # Up selects actual size even for a small image.
    Wait-RedWidth 32 'actual size'
    Press-Key 0x28
    Wait-RedWidth 96 'fit restored'
    Click-Control 201
    Wait-RedWidth 32 'toolbar actual size'
    [IvWindowCheck]::Post($window, 0x020A, (2400 -shl 16)) # 20 forward wheel detents
    Wait-RedWidth 96 'wheel zoom capped at 3x'
    [IvWindowCheck]::Post($window, 0x020A, (-2400 -shl 16))
    Wait-RedWidth 96 'wheel zoom clamped at fit'

    Press-Key 0x27
    Wait-Title '2.webp'
    Press-Key 0x27
    Wait-Title '10.avif'
    Press-Key 0x25 # left
    Wait-Title '2.webp'
    Click-Control 202
    Wait-Title '1.png'
    Click-Control 204
    Wait-Title '2.webp'

    $playLabel = [IvWindowCheck]::Text($controls[203])
    Click-Control 203
    Wait-For 'slideshow pause control' { [IvWindowCheck]::Text($controls[203]) -cne $playLabel }
    Wait-Title '10.avif' 35000 # Longest supported interval is 30 seconds.
    Click-Control 203
    Wait-For 'slideshow play control' { [IvWindowCheck]::Text($controls[203]) -ceq $playLabel }

    if ([Environment]::UserInteractive) {
        Click-Control 205
        Wait-For 'settings popup' { [IvWindowCheck]::MenuOpen($window) }
        [IvWindowCheck]::Post($window, 0x001F, 0) # WM_CANCELMODE dismisses without changing saved preferences.
        Wait-For 'settings popup dismissal' { -not [IvWindowCheck]::MenuOpen($window) }
    } else {
        Write-Host 'Settings control found; popup interaction skipped on noninteractive window station.'
    }

    $process.Refresh()
    Write-Host ('Startup to title: {0} ms. Startup to first sampled JPEG preview: {1} ms. Peak working set: {2:N1} MiB.' -f
        $initialTitleMs, $firstFrameMs, ($process.PeakWorkingSet64 / 1MB))
    [IvWindowCheck]::Post($window, 0x0010, 0) # WM_CLOSE
    if (-not $process.WaitForExit(10000) -or $process.ExitCode -ne 0) {
        throw 'Viewer did not exit normally after WM_CLOSE.'
    }
} finally {
    if ($null -ne $process) {
        if (-not $process.HasExited) {
            $process.Kill()
            $process.WaitForExit()
        }
        $process.Dispose()
    }
    [IO.Directory]::Delete($area, $true)
}
