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
    static extern uint GetDpiForWindow(IntPtr h);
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

    static int[] Capture(IntPtr h, Func<Rect, IntPtr, int[]> measure) {
        // Match the viewer's physical pixels even when the runner uses display scaling.
        var previousDpi = SetThreadDpiAwarenessContext((IntPtr)(-4));
        IntPtr dc = IntPtr.Zero, bitmap = IntPtr.Zero, old = IntPtr.Zero;
        try {
            Rect r;
            if (!GetClientRect(h, out r) || r.right < 1 || r.bottom < 1) return new int[2];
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
            return measure(r, pixels);
        } finally {
            if (old != IntPtr.Zero) SelectObject(dc, old);
            if (bitmap != IntPtr.Zero) DeleteObject(bitmap);
            if (dc != IntPtr.Zero) DeleteDC(dc);
            if (previousDpi != IntPtr.Zero) SetThreadDpiAwarenessContext(previousDpi);
        }
    }

    static int[] Sample(IntPtr h, Func<Rect, IntPtr, int[]> measure) {
        // PrintWindow is synchronous. Bound the probe so an unresponsive viewer fails CI.
        var capture = Task.Run(() => Capture(h, measure));
        if (!capture.Wait(5000)) throw new TimeoutException("Viewer timed out rendering its client area.");
        return capture.Result;
    }

    public static int[] PixelSize(IntPtr h, int rgb) {
        return Sample(h, (r, pixels) => {
            // Find the longest vertical color run at the center, then measure its width.
            int longest = 0, midY = 0, run = 0;
            for (int y = 0; y < r.bottom; y++) {
                int pixel = Marshal.ReadInt32(pixels, checked((y * r.right + r.right / 2) * 4));
                run = IsFixtureColor(pixel, rgb) ? run + 1 : 0;
                if (run > longest) { longest = run; midY = y - run / 2; }
            }
            if (longest < 3) return new int[2];
            var row = new int[r.right];
            Marshal.Copy(IntPtr.Add(pixels, checked(midY * r.right * 4)), row, 0, row.Length);
            int width = 0;
            for (int x = 0; x < row.Length; x++) if (IsFixtureColor(row[x], rgb)) width++;
            return new int[] { width, longest };
        });
    }
    public static int[] DisposalCorner(IntPtr h) {
        // The 8x6 test GIF at 3x has a green bottom-right pixel only on frame 4.
        return Sample(h, (r, pixels) => {
            int bar = ((int)GetDpiForWindow(h) * 58 + 48) / 96;
            int x = r.right / 2 + 10, y = (r.bottom - bar) / 2 + 7;
            int corner = Marshal.ReadInt32(pixels, checked((y * r.right + x) * 4));
            return new int[] { corner & 0xffffff, Marshal.ReadInt32(pixels) & 0xffffff };
        });
    }

    [DllImport("user32.dll")]
    public static extern bool IsWindowVisible(IntPtr h);
    public static int PixelWidth(IntPtr h, int rgb) { return PixelSize(h, rgb)[0]; }
    [DllImport("user32.dll")] public static extern bool IsZoomed(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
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
    public static void SideButton(IntPtr target, int button) {
        // Real WM_XBUTTONDOWN/UP pair, including the button state and a client point.
        // Sending both synchronously catches handlers that navigate on both edges.
        IntPtr result;
        var point = (IntPtr)0x00040004;
        int which = button << 16;
        int pressed = which | (button == 1 ? 0x20 : 0x40);
        if (SendValue(target, 0x020B, (IntPtr)pressed, point, 2, 3000, out result) == IntPtr.Zero ||
            SendValue(target, 0x020C, (IntPtr)which, point, 2, 3000, out result) == IntPtr.Zero)
            throw new Win32Exception();
    }
    public static void BrowserCommand(IntPtr target, IntPtr source, int command) {
        IntPtr result;
        int data = (0x8000 | command) << 16; // FAPPCOMMAND_MOUSE
        if (SendValue(target, 0x0319, source, (IntPtr)data, 2, 3000, out result) == IntPtr.Zero ||
            result == IntPtr.Zero) throw new Exception("Viewer did not consume the mouse application command.");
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
function Wait-FittedStrip([int] $Rgb, [bool] $Vertical) {
    Wait-For '4096 x 80 strip fitted without cropping' {
        $size = [IvWindowCheck]::PixelSize($window, $Rgb)
        $long, $short = if ($Vertical) { $size[1], $size[0] } else { $size[0], $size[1] }
        $long -gt 200 -and $short -lt 78 -and [Math]::Abs($short - $long * 80 / 4096) -le 2
    }
}
function Open-Exclusive([string] $File) {
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    do {
        try { return [IO.File]::Open($File, 'Open', 'Read', 'None') }
        catch {
            if (($_.Exception.GetBaseException().HResult -band 0xFFFF) -ne 32) { throw }
            Start-Sleep -Milliseconds 30
        }
    } while ($deadline.ElapsedMilliseconds -lt 2000)
    throw "Could not acquire exclusive read guard for $File."
}
function Replace-Fixture([string] $Candidate, [string] $Source) {
    $before = Get-Item -LiteralPath $Candidate
    $oldLength = $before.Length
    $oldTime = $before.LastWriteTimeUtc
    Wait-For "write access to temporary fixture $($before.Name)" {
        try { [IO.File]::Copy($Source, $Candidate, $true); return $true }
        catch {
            if (($_.Exception.GetBaseException().HResult -band 0xFFFF) -ne 32) { throw }
            return $false
        }
    } 2000
    [IO.File]::SetLastWriteTimeUtc($Candidate, $oldTime.AddSeconds(30))
    $changed = Get-Item -LiteralPath $Candidate
    if ($changed.Length -eq $oldLength -or $changed.LastWriteTimeUtc -eq $oldTime) { throw 'Replacement stamp unchanged.' }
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
    Copy-Item (Join-Path $sourceFixtures 'wide.png') (Join-Path $album '4-wide.png')
    Copy-Item (Join-Path $sourceFixtures 'tall-motion.gif') (Join-Path $album '6-tall.gif')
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
    Press-Key 0x28
    Wait-For 'JPEG overview after panning' { [IvWindowCheck]::PixelWidth($window, 0x4693FD) -gt 100 }
    foreach ($case in @(
        @{ File = '10.avif'; Button = 1; Out = $window; Back = $controls[203] },
        @{ File = '1.png'; Button = 2; Out = $window; Back = $controls[204] }
    )) {
        # Allow the tiny neighbors to warm while no slideshow is active. Keep BOTH files
        # unavailable for data opens until the round trip finishes, including the return.
        Start-Sleep -Milliseconds 500
        $originGuard = Open-Exclusive (Join-Path $album '11.jpg')
        $neighborGuard = $null
        try {
            $neighborGuard = Open-Exclusive (Join-Path $album $case.File)
            [IvWindowCheck]::SideButton($case.Out, $case.Button)
            Wait-Title $case.File
            Wait-RedWidth 32 "manual cache hit for $($case.File)"
            if ([IvWindowCheck]::Text($window) -cne "$($case.File) | IV-Lite") { throw 'Mouse press skipped a file.' }
            [IvWindowCheck]::SideButton($case.Back, (3 - $case.Button))
            Wait-Title '11.jpg'
            Wait-For 'immediate return from cached JPEG while source remains locked' {
                [IvWindowCheck]::PixelWidth($window, 0x4693FD) -gt 100
            }
            if ([IvWindowCheck]::Text($window) -cne '11.jpg | IV-Lite') { throw 'Return press skipped a file.' }
        } finally {
            if ($neighborGuard) { $neighborGuard.Dispose() }
            $originGuard.Dispose()
        }
    }
    # Reverse and re-request a cached neighbor without waiting for its metadata handoff.
    # This also wraps from the last natural-sort entry to the first.
    Press-Key 0x27
    Press-Key 0x25
    Press-Key 0x27
    Wait-Title '1.png'
    Wait-RedWidth 32 'small PNG opens at 100 percent'
    [IvWindowCheck]::Post($window, 0x020A, (120 -shl 16))
    Wait-RedWidth 38 'first still-image wheel detent'
    [IvWindowCheck]::Post($window, 0x020A, (120 -shl 16))
    Wait-RedWidth 46 'second still-image wheel detent'
    [IvWindowCheck]::Post($window, 0x020A, (-120 -shl 16))
    Wait-RedWidth 38 'reversed still-image wheel detent'
    Press-Key 0x26 # Up selects actual size even for a small image.
    Wait-RedWidth 32 'actual size'
    Press-Key 0x28
    Wait-RedWidth 96 'fit restored'
    Click-Control 201
    Wait-RedWidth 32 'toolbar actual size'
    Click-Control 201
    Wait-RedWidth 96 'second actual-size click restores fit'
    [IvWindowCheck]::Post($window, 0x020A, (2400 -shl 16)) # 20 forward wheel detents
    Wait-RedWidth 96 'wheel zoom capped at 3x'
    [IvWindowCheck]::Post($window, 0x020A, (-2400 -shl 16))
    Wait-RedWidth 32 'wheel zoom clamped at 100 percent for a small still'

    Press-Key 0x27
    Wait-Title '2.webp'
    Wait-RedWidth 32 'animated WebP starts at 100 percent'
    [IvWindowCheck]::Post($window, 0x020A, (120 -shl 16))
    Wait-For 'animation advances to green at 120 percent' {
        [Math]::Abs([IvWindowCheck]::PixelWidth($window, 0x19C553) - 38) -le 2
    }
    Wait-RedWidth 38 'animation retains zoom across loop'
    [IvWindowCheck]::Post($window, 0x020A, (-120 -shl 16))
    Wait-RedWidth 32 'small animation shrinks back to 100 percent'
    Click-Control 201
    Wait-RedWidth 96 'actual-size button fits animation'

    # Deliver WM_SIZE synchronously while retaining a drawable client area, so each
    # sample can verify the same displayed frame throughout an entire 660ms loop.
    [IvWindowCheck]::ControlMessage($window, 0x0005, 1) | Out-Null
    $pausedColor = @(0xEC2143, 0x19C553, 0x1971EF) | Where-Object {
        [IvWindowCheck]::PixelWidth($window, $_) -gt 90
    } | Select-Object -First 1
    if ($null -eq $pausedColor) { throw 'No animation frame to sample while paused.' }
    $pause = [Diagnostics.Stopwatch]::StartNew()
    do {
        if ([IvWindowCheck]::PixelWidth($window, $pausedColor) -lt 90) { throw 'Animation advanced while minimized.' }
        Start-Sleep -Milliseconds 30
    } while ($pause.ElapsedMilliseconds -lt 850)
    [IvWindowCheck]::Post($window, 0x0112, 0xF020) # SC_MINIMIZE
    Wait-For 'minimized animation window' { [IvWindowCheck]::IsIconic($window) }
    [IvWindowCheck]::Post($window, 0x0112, 0xF120) # SC_RESTORE
    Wait-For 'animation window restored' { -not [IvWindowCheck]::IsIconic($window) }
    Wait-For 'animation advances after restore' { [IvWindowCheck]::PixelWidth($window, $pausedColor) -eq 0 }
    Wait-RedWidth 96 'restored animation retains zoom and loops'

    # Replace a manually prefetched neighbor, then replace it again while displayed.
    # Navigate away and back to ensure the saved outgoing frame is revalidated too.
    $candidate = Join-Path $album '4-wide.png'
    Replace-Fixture $candidate (Join-Path $sourceFixtures 'replacement.png')
    [IvWindowCheck]::BrowserCommand($window, $controls[204], 2) # APPCOMMAND_BROWSER_FORWARD
    Wait-Title '4-wide.png'
    Wait-For 'changed manual neighbor pixels' {
        [Math]::Abs([IvWindowCheck]::PixelWidth($window, 0xFDC52D) - 39) -le 2
    }
    Replace-Fixture $candidate (Join-Path $sourceFixtures 'wide.png')
    [IvWindowCheck]::BrowserCommand($window, $window, 1) # APPCOMMAND_BROWSER_BACKWARD
    Wait-Title '2.webp'
    Press-Key 0x27
    Wait-Title '4-wide.png'
    Wait-FittedStrip 0x16B1BF $false # Only the width exceeds the viewport.
    Press-Key 0x27
    Wait-Title '6-tall.gif'
    Wait-FittedStrip 0xD76925 $true # Only the height of this animation exceeds the viewport.
    Press-Key 0x26
    Wait-For 'tall animation at actual size' { [IvWindowCheck]::PixelWidth($window, 0xD76925) -ge 78 }
    Press-Key 0x28
    Wait-FittedStrip 0xD76925 $true
    Click-Control 204
    Wait-Title '10.avif'
    Click-Control 202
    Wait-Title '6-tall.gif'
    Click-Control 204
    Wait-Title '10.avif'
    Press-Key 0x27
    Wait-Title '11.jpg'
    Wait-For 'large JPEG visible before playback' { [IvWindowCheck]::PixelWidth($window, 0x4693FD) -gt 100 }

    $playLabel = [IvWindowCheck]::Text($controls[203])
    Click-Control 203
    Wait-For 'slideshow pause control' { [IvWindowCheck]::Text($controls[203]) -cne $playLabel }
    # Let the 95-byte PNG decode during the current slide, then prevent any new data opens.
    # Fresh pixels while this guard is held prove that a decoded successor was available.
    Start-Sleep -Milliseconds 600
    $guard = Open-Exclusive (Join-Path $album '1.png')
    try {
        if ([IvWindowCheck]::Text($window) -cne '11.jpg | IV-Lite') { throw 'Guard installed after slide changed.' }
        Wait-Title '1.png' 35000 # Natural-order wrap from 11.jpg.
        Wait-RedWidth 32 'prefetched static pixels despite denied reopens'
    } finally { $guard.Dispose() }

    # The prefetched WebP decoder keeps a read mapping that denies write access.
    # This read-only test of the sharing mode never writes to the fixture.
    Start-Sleep -Milliseconds 250
    Wait-For 'upcoming WebP opened during the preceding PNG slide' {
        if ([IvWindowCheck]::Text($window) -cne '1.png | IV-Lite') { throw 'Animation was opened too late.' }
        try {
            $probe = [IO.File]::Open((Join-Path $album '2.webp'), 'Open', 'Write', 'ReadWrite, Delete')
            $probe.Dispose()
            return $false
        } catch {
            if (($_.Exception.GetBaseException().HResult -band 0xFFFF) -ne 32) { throw }
            return $true
        }
    }
    Wait-Title '2.webp' 35000
    Wait-For 'green frame after cached animated handoff' { [IvWindowCheck]::PixelWidth($window, 0x19C553) -ge 30 }
    Wait-RedWidth 32 'cached animation continues looping'

    # Change the next already-warmed candidate inside the disposable album.
    Replace-Fixture $candidate (Join-Path $sourceFixtures 'replacement.png')
    if ([IvWindowCheck]::Text($window) -cne '2.webp | IV-Lite') { throw 'File was replaced after transition.' }
    Wait-Title '4-wide.png' 35000
    Wait-For 'updated pixels after replacing prefetched file' {
        [Math]::Abs([IvWindowCheck]::PixelWidth($window, 0xFDC52D) - 39) -le 2
    }
    Click-Control 203
    Wait-For 'slideshow play control' { [IvWindowCheck]::Text($controls[203]) -ceq $playLabel }
    # Start on item 3 of 6. Fourteen right/right/left groups advance by two
    # after wrapping. Post the whole burst without waiting for individual decodes.
    foreach ($i in 1..14) {
        Press-Key 0x27
        Press-Key 0x27
        Press-Key 0x25
    }
    # The click is queued on the same UI thread after all 84 key messages.
    Click-Control 205
    Wait-For 'settings window' { [IvWindowCheck]::Find($process.Id, 'IVLiteSettings') -ne [IntPtr]::Zero }
    Wait-Title '10.avif'
    Wait-RedWidth 32 'final frame after 42 queued navigation keys'
    $settings = [IvWindowCheck]::Find($process.Id, 'IVLiteSettings')
    if ([IvWindowCheck]::Text($settings) -ne '设置 | IV-Lite') { throw 'Unexpected settings title' }
    foreach ($id in @(401,402,403,404,405,406,455) + (420..434)) {
        if ([IvWindowCheck]::GetDlgItem($settings, $id) -eq [IntPtr]::Zero) { throw "Missing settings control $id" }
    }
    Wait-For 'automatic check initiated without opening the updates control' {
        (Get-ItemProperty 'HKCU:\Software\IV-Lite').PSObject.Properties['LastUpdateCheck']
    }
    [IvWindowCheck]::Post([IvWindowCheck]::GetDlgItem($settings, 405), 0xF5, 0)
    Wait-For 'latest-release response in settings' {
        [IvWindowCheck]::Text([IvWindowCheck]::GetDlgItem($settings, 455)) -match '已是最新'
    } 40000
    $fullscreen = [IvWindowCheck]::GetDlgItem($settings, 403)
    $folderSort = [IvWindowCheck]::GetDlgItem($settings, 406)
    if ([IvWindowCheck]::ControlMessage($folderSort, 0xF0, 0) -ne 1) { throw 'Folder sorting must default to on' }
    [IvWindowCheck]::Post($folderSort, 0xF5, 0)
    $jfif = [IvWindowCheck]::GetDlgItem($settings, 422)
    if ([IvWindowCheck]::ControlMessage($jfif, 0xF0, 0) -ne 1) { throw 'JFIF missing from default registration' }
    [IvWindowCheck]::Post($jfif, 0xF5, 0)
    [IvWindowCheck]::Post($fullscreen, 0xF5, 0)
    Wait-For 'edited checkbox states' {
        [IvWindowCheck]::ControlMessage($folderSort, 0xF0, 0) -eq 0 -and
        [IvWindowCheck]::ControlMessage($jfif, 0xF0, 0) -eq 0 -and [IvWindowCheck]::ControlMessage($fullscreen, 0xF0, 0) -eq 1
    }
    if ([IvWindowCheck]::ControlMessage([IvWindowCheck]::GetDlgItem($settings, 401), 0x14E, 0) -ne 0) { throw 'Cannot select 1 second' }
    [IvWindowCheck]::Post([IvWindowCheck]::GetDlgItem($settings, 1), 0xF5, 0)
    Wait-For 'saved settings' { [IvWindowCheck]::Find($process.Id, 'IVLiteSettings') -eq [IntPtr]::Zero }
    # The dialog HWND is destroyed before the owner applies and persists the preferences.
    Wait-For 'owner applied the saved preferences' {
        $prefs = Get-ItemProperty 'HKCU:\Software\IV-Lite'
        $prefs.PSObject.Properties['Interval'] -and $prefs.Interval -eq 1 -and
            $prefs.PSObject.Properties['FollowFolderSort'] -and $prefs.FollowFolderSort -eq 0 -and
            $prefs.PSObject.Properties['FullscreenSlideshow'] -and $prefs.FullscreenSlideshow -eq 1
    }

    # Disabling folder sorting takes effect without reopening the image.
    Click-Control 204
    Wait-Title '11.jpg'
    Click-Control 202
    Wait-Title '10.avif'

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
    $folderSort = [IvWindowCheck]::GetDlgItem($settings, 406)
    if ([IvWindowCheck]::ControlMessage($folderSort, 0xF0, 0) -ne 0) { throw 'Folder sorting did not persist' }
    [IvWindowCheck]::Post($folderSort, 0xF5, 0)
    [IvWindowCheck]::Post([IvWindowCheck]::GetDlgItem($settings,422),0xF5,0)
    [IvWindowCheck]::Post([IvWindowCheck]::GetDlgItem($settings,2),0xF5,0) # Cancel must discard edits
    Wait-For 'settings cancellation' { [IvWindowCheck]::Find($process.Id, 'IVLiteSettings') -eq [IntPtr]::Zero }
    if ((Get-ItemProperty 'HKCU:\Software\IV-Lite').FollowFolderSort -ne 0) { throw 'Cancel changed folder sorting' }

    $process.Refresh()
    Write-Host ('Startup to title: {0} ms. Startup to first sampled JPEG preview: {1} ms. Peak working set: {2:N1} MiB.' -f
        $initialTitleMs, $firstFrameMs, ($process.PeakWorkingSet64 / 1MB))
    [IvWindowCheck]::Post($window, 0x0112, 0xF030) # SC_MAXIMIZE
    Wait-For 'maximized viewer' { [IvWindowCheck]::IsZoomed($window) }
    [IvWindowCheck]::Post($window, 0x0112, 0xF020) # SC_MINIMIZE
    Wait-For 'minimized viewer' { [IvWindowCheck]::IsIconic($window) }
    foreach ($expectedMax in @($true, $false)) {
        [IvWindowCheck]::Post($window, 0x0010, 0)
        if (!$process.WaitForExit(10000) -or $process.ExitCode -ne 0) { throw 'Viewer did not close normally.' }
        $process.Dispose()
        $process = [Diagnostics.Process]::Start($start)
        Wait-For 'reopened viewer' { [IvWindowCheck]::Find($process.Id) -ne [IntPtr]::Zero }
        $window = [IvWindowCheck]::Find($process.Id)
        Wait-Title '11.jpg'
        Wait-For 'saved maximize/restore state' { [IvWindowCheck]::IsZoomed($window) -eq $expectedMax }
        [IvWindowCheck]::Post($window, 0x0112, 0xF120) # SC_RESTORE
        Wait-For 'ordinary window before closing' { ![IvWindowCheck]::IsZoomed($window) }
    }
    [IvWindowCheck]::Post($window, 0x0010, 0)
    if (!$process.WaitForExit(10000) -or $process.ExitCode -ne 0) { throw 'Viewer did not exit normally.' }
    $process.Dispose()
    $start.ArgumentList[0] = Join-Path $sourceFixtures 'disposal-previous.gif'
    $process = [Diagnostics.Process]::Start($start)
    Wait-For 'transparent animation window' { [IvWindowCheck]::Find($process.Id) -ne [IntPtr]::Zero }
    $window = [IvWindowCheck]::Find($process.Id)
    Wait-Title 'disposal-previous.gif'
    Wait-For 'transparent animation displayed at 3x' {
        Press-Key 0x28 # May be delivered before the first frame on slow machines.
        [IvWindowCheck]::PixelWidth($window, 0xFF0000) -gt 4
    }
    Wait-For 'opaque corner appears' {
        $colors = [IvWindowCheck]::DisposalCorner($window)
        (($colors[0] -shr 8) -band 255) -gt 176 -and ($colors[0] -shr 16) -lt 80 -and ($colors[0] -band 255) -lt 80
    }
    Wait-For 'transparent corner restores canvas background' {
        $colors = [IvWindowCheck]::DisposalCorner($window)
        $colors[0] -eq $colors[1]
    }
    [IvWindowCheck]::Post($window, 0x0010, 0)
    if (!$process.WaitForExit(10000) -or $process.ExitCode -ne 0) { throw 'Viewer did not exit normally.' }
    Write-Host 'Manual two-way cache and immediate return under file locks, mouse navigation, zoom, slideshow cache, animation, updates and window-state checks passed.'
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
