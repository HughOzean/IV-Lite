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

    public static IntPtr Find(uint processId, string className = "IVLiteViewer") {
        IntPtr h = IntPtr.Zero;
        while ((h = FindWindowEx(IntPtr.Zero, h, className, null)) != IntPtr.Zero) {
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

    [DllImport("user32.dll")]
    public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")]
    static extern bool GetWindowRect(IntPtr h, out Rect rect);
    public static string Bounds(IntPtr h) {
        Rect r;
        if (!GetWindowRect(h, out r)) throw new Win32Exception();
        return $"{r.left},{r.top},{r.right},{r.bottom}";
    }
    public static void Mouse(IntPtr h, uint msg, int x, int y) {
        int coordinates = ((y & 65535) << 16) | (x & 65535);
        if (!PostMessage(h, msg, (IntPtr)(msg == 0x202 ? 0 : 1), (IntPtr)coordinates))
            throw new Win32Exception();
    }
    [DllImport("user32.dll", EntryPoint="SendMessageTimeoutW", SetLastError=true)]
    static extern IntPtr SendValue(IntPtr h, uint msg, IntPtr w, IntPtr l, uint flags, uint timeout, out IntPtr result);
    public static int ControlMessage(IntPtr h, uint msg, int w) {
        IntPtr result;
        if (SendValue(h, msg, (IntPtr)w, IntPtr.Zero, 2, 3000, out result) == IntPtr.Zero)
            throw new Win32Exception();
        return result.ToInt32();
    }

    [StructLayout(LayoutKind.Sequential)]
    struct Point { public int x, y; }
    [DllImport("user32.dll")] static extern bool GetCursorPos(out Point point);
    [DllImport("user32.dll")] static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] static extern bool ClientToScreen(IntPtr h, ref Point point);
    [DllImport("user32.dll")] static extern IntPtr WindowFromPoint(Point point);
    [DllImport("user32.dll")] static extern bool UpdateWindow(IntPtr h);
    [DllImport("user32.dll")] static extern bool GetUpdateRect(IntPtr h, IntPtr rect, bool erase);

    public static string CheckButtonHover(IntPtr button) {
        var dpi = SetThreadDpiAwarenessContext((IntPtr)(-4));
        Point previous;
        bool restore = GetCursorPos(out previous);
        try {
            Rect bounds;
            if (!restore || !GetClientRect(button, out bounds)) return "Hover probe skipped: no input desktop.";
            var client = new Point {x = bounds.right/2, y = bounds.bottom/2};
            var hit = client;
            if (!ClientToScreen(button, ref hit) || !SetCursorPos(hit.x, hit.y) || WindowFromPoint(hit) != button)
                return "Hover probe skipped: toolbar is not on the runner's input desktop.";
            int coords = (client.y << 16) | client.x;
            IntPtr result;
            Action<uint, int> send = (msg, lp) => {
                if (SendValue(button, msg, IntPtr.Zero, (IntPtr)lp, 2, 1000, out result) == IntPtr.Zero)
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Button did not process a hover message.");
            };
            send(0x200, coords);
            UpdateWindow(button);
            // The two theme fills differ from both backgrounds well beyond the PNG
            // probe's color tolerance. Capture the actual owner-drawn child window.
            int color = PixelWidth(button, 0xE4EBF4) >= 6 ? 0xE4EBF4 : 0x3A3F48;
            if (PixelWidth(button, color) < 6) throw new Exception("Toolbar is missing its hovered appearance.");
            int invalid = 0;
            for (int i = 0; i < 40; i++) {
                UpdateWindow(button);
                send(0x200, coords + (i & 1)); // Both locations remain inside the same child.
                if (GetUpdateRect(button, IntPtr.Zero, false)) invalid++;
            }
            if (invalid > 8 || PixelWidth(button, color) < 6)
                throw new Exception("Repeated in-button moves caused repaint churn or lost the hover state (" + invalid + "/40).");
            if (!SetCursorPos(hit.x, hit.y - bounds.bottom * 2))
                return "Hover exit probe skipped: runner lost the input desktop.";
            send(0x2A3, 0);
            if (PixelWidth(button, color) >= 6) throw new Exception("Toolbar hover fill persisted after pointer exit.");
            return "Toolbar hover, exit, and 40 moves within one button passed (" + invalid + " pending repaints).";
        } finally {
            if (restore) SetCursorPos(previous.x, previous.y);
            if (dpi != IntPtr.Zero) SetThreadDpiAwarenessContext(dpi);
        }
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
    $app = $sourceExe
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

    # Follow an off-center 400 px red patch in the 8192 x 4096 fixture during a held drag.
    Press-Key 0x26
    [IvWindowCheck]::Mouse($window, 0x201, 100, 100)
    for ($i = 1; $i -le 40; $i++) {
        [IvWindowCheck]::Mouse($window, 0x200, (100 - 52*$i), (100 - 24*$i))
    }
    Wait-For 'actual-size panning before mouse release' { [IvWindowCheck]::PixelWidth($window, 0xEC2143) -ge 380 }
    [IvWindowCheck]::Mouse($window, 0x202, -1980, -860)

    $controls = @{}
    foreach ($id in 201..205) {
        $control = [IvWindowCheck]::GetDlgItem($window, $id)
        if ($control -eq [IntPtr]::Zero -or -not [IvWindowCheck]::Text($control)) {
            throw "Toolbar control $id is missing or unlabeled."
        }
        $controls[$id] = $control
    }
    Write-Host ([IvWindowCheck]::CheckButtonHover($controls[204]))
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

    Click-Control 205
    Wait-For 'settings window' { [IvWindowCheck]::Find($process.Id, 'IVLiteSettings') -ne [IntPtr]::Zero }
    $settings = [IvWindowCheck]::Find($process.Id, 'IVLiteSettings')
    if ([IvWindowCheck]::Text($settings) -ne '设置 | IV-Lite') { throw 'Unexpected settings title' }
    foreach ($id in @(401,402,403,404) + (420..434)) {
        if ([IvWindowCheck]::GetDlgItem($settings, $id) -eq [IntPtr]::Zero) { throw "Missing settings control $id" }
    }
    $fullscreen = [IvWindowCheck]::GetDlgItem($settings, 403)
    $jfif = [IvWindowCheck]::GetDlgItem($settings, 422)
    if ([IvWindowCheck]::ControlMessage($jfif, 0xF0, 0) -ne 1) { throw 'JFIF missing from default registration' }
    [IvWindowCheck]::Post($jfif, 0xF5, 0)
    [IvWindowCheck]::Post($fullscreen, 0xF5, 0)
    [void][IvWindowCheck]::ControlMessage([IvWindowCheck]::GetDlgItem($settings, 401), 0x14E, 0) # one second
    [IvWindowCheck]::Post([IvWindowCheck]::GetDlgItem($settings, 1), 0xF5, 0)
    Wait-For 'saved settings' { [IvWindowCheck]::Find($process.Id, 'IVLiteSettings') -eq [IntPtr]::Zero }
    if ((Get-ItemPropertyValue 'HKCU:\Software\IV-Lite' Interval) -ne 1) { throw 'Interval did not persist' }
    if ((Get-ItemPropertyValue 'HKCU:\Software\IV-Lite' FullscreenSlideshow) -ne 1) { throw 'Fullscreen did not persist' }

    $windowedBounds = [IvWindowCheck]::Bounds($window)
    Click-Control 203
    Wait-For 'fullscreen without toolbar' { ![IvWindowCheck]::IsWindowVisible($controls[203]) }
    Wait-Title '11.jpg'
    Press-Key 0x1B # Esc stops playback and restores the window
    Wait-For 'windowed playback restored' {
        [IvWindowCheck]::IsWindowVisible($controls[203]) -and [IvWindowCheck]::Bounds($window) -eq $windowedBounds
    }
    Click-Control 205
    Wait-For 'reopened settings' { [IvWindowCheck]::Find($process.Id, 'IVLiteSettings') -ne [IntPtr]::Zero }
    $settings = [IvWindowCheck]::Find($process.Id, 'IVLiteSettings')
    if ([IvWindowCheck]::ControlMessage([IvWindowCheck]::GetDlgItem($settings,422),0xF0,0) -ne 0) { throw 'Unchecked association did not persist' }
    [IvWindowCheck]::Post([IvWindowCheck]::GetDlgItem($settings,422),0xF5,0)
    [IvWindowCheck]::Post([IvWindowCheck]::GetDlgItem($settings,2),0xF5,0) # Cancel must discard edits
    Wait-For 'settings cancellation' { [IvWindowCheck]::Find($process.Id, 'IVLiteSettings') -eq [IntPtr]::Zero }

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
