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

    $start = [Diagnostics.ProcessStartInfo]::new()
    $start.FileName = $app
    $start.WorkingDirectory = $area
    $start.UseShellExecute = $false
    $start.ArgumentList.Add((Join-Path $album '1.png'))
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $process = [Diagnostics.Process]::Start($start)
    Wait-For 'main window' { [IvWindowCheck]::Find($process.Id) -ne [IntPtr]::Zero } 15000
    $window = [IvWindowCheck]::Find($process.Id)
    Wait-Title '1.png'
    $initialTitleMs = $timer.ElapsedMilliseconds

    $controls = @{}
    foreach ($id in 201..205) {
        $control = [IvWindowCheck]::GetDlgItem($window, $id)
        if ($control -eq [IntPtr]::Zero -or -not [IvWindowCheck]::Text($control)) {
            throw "Toolbar control $id is missing or unlabeled."
        }
        $controls[$id] = $control
    }
    Press-Key 0x27 # right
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
    Press-Key 0x26 # actual size
    Press-Key 0x28 # fit
    Click-Control 201

    if ([Environment]::UserInteractive) {
        Click-Control 205
        Wait-For 'settings popup' { [IvWindowCheck]::MenuOpen($window) }
        [IvWindowCheck]::Post($window, 0x001F, 0) # WM_CANCELMODE dismisses without changing saved preferences.
        Wait-For 'settings popup dismissal' { -not [IvWindowCheck]::MenuOpen($window) }
    } else {
        Write-Host 'Settings control found; popup interaction skipped on noninteractive window station.'
    }

    $process.Refresh()
    Write-Host ('Main window with initial filename: {0} ms. Peak working set during UI smoke test: {1:N1} MiB.' -f
        $initialTitleMs, ($process.PeakWorkingSet64 / 1MB))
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
